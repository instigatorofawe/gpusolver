// plo_validate: PV2-PV4 runs of the exact PLO engine (PL4v, docs/design/pl4v.md §2.2, §3.6).
//
//   plo_validate clairvoyance [--k 4] [--bettor 0|1] [--bet-pct 100] [--v 0.5] [--iters N] [--check-every N]
//       The clairvoyance game: the closed-form profile's exploitability and values in the engine, then a DCFR
//       curve with the bluff / call frequencies and the game value against the closed form.
//   plo_validate lp [--k 4] [--board B] [--hands N] [--pot P] [--stack S] [--bet ..] [--raise ..] [--iters N]
//                   [--check-every N] [--seed S]
//       Random river spot with N hands per side (<= 50): the sequence-form LP's value and profile (its
//       exploitability in the engine), then a DCFR curve with the best-response bracket around the LP value.
//   plo_validate river [--k 4] [--board B] [--hands 0] [--bet ..] [--raise ..] [--pot P] [--stack S] [--iters
//   N]
//                      [--check-every N] [--threads T] [--seed S] [--f64-ref] [--suit-perm] [--self-sym]
//       PV3: a river root (0 hands = every live hand): curve, zero-sum, nuts never fold; --f64-ref the f64
//       reference on the final profile; --suit-perm a second solve of the suit-permuted spot (exploitability
//       and per-hand EVs); --self-sym hand h against its image under the clubs <-> spades swap (boards
//       without clubs and spades, hand sets closed under the swap).
//   plo_validate turn [--k 4] [--board B] [--hands 0] [--bet ..] [--raise ..] [--pot P] [--stack S] [--iters
//   N]
//                     [--check-every N] [--threads T] [--seed S] [--determinism T2] [--det-iters N]
//                     [--estimate-only]
//       PV4: a turn root: estimate vs build vs peak RSS, curve; --determinism T2 also runs --det-iters
//       iterations at --threads and at T2 threads (one solver after the other) and compares state hashes.
//   plo_validate --smoke   every subcommand at toy size (CTest).
//
// Every run prints the load average at its start and end and the peak RSS; one line "RESULT ..." per check.

#include <sys/resource.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "plo_validation.hpp"

using namespace gs;
using namespace gs::plo_valid;
using Clock = std::chrono::steady_clock;

namespace {

double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

std::string load_avg() {
  double l[3] = {0, 0, 0};
  if (getloadavg(l, 3) != 3) return "n/a";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.2f %.2f %.2f", l[0], l[1], l[2]);
  return buf;
}

double peak_rss_mb() {
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
  return double(ru.ru_maxrss) / 1e6;  // bytes
#else
  return double(ru.ru_maxrss) * 1024.0 / 1e6;  // KiB (1024 bytes)
#endif
}

Variant variant_of(int k) {
  return k == 2 ? Variant::kNlhe : k == 4 ? Variant::kPlo4 : k == 5 ? Variant::kPlo5 : Variant::kPlo6;
}

TreeConfig pl_config(Street st, int pot, int stack, const std::string& bet, const std::string& raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s)
    c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

// n random hands not touching `dead` (0 or more than the live count: every live hand, weight 1).
HandSet make_set(int k, CardMask dead, int n, std::mt19937_64& rng) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::vector<float> w;
  if (n > 0 && size_t(n) < all.size()) {
    std::shuffle(all.begin(), all.end(), rng);
    all.resize(size_t(n));
    std::uniform_real_distribution<float> u(0.05f, 1.f);
    for (size_t i = 0; i < all.size(); ++i) w.push_back(u(rng));
  } else {
    w.assign(all.size(), 1.f);
  }
  return make_hand_set(k, all, w);
}

// The set closed under pi (every hand with its image; weights carried over).
HandSet close_under(const HandSet& h, const SuitPerm& pi) {
  std::unordered_map<CardMask, std::pair<HoleCards, float>> m;
  for (int i = 0; i < h.size(); ++i) {
    m.emplace(h.masks[size_t(i)], std::make_pair(h.cards[size_t(i)], h.weights[size_t(i)]));
    const HoleCards ph = permute(h.cards[size_t(i)], pi);
    m.emplace(ph.mask(), std::make_pair(ph, h.weights[size_t(i)]));
  }
  std::vector<HoleCards> hc;
  std::vector<float> w;
  for (const auto& [mask, hw] : m) {
    hc.push_back(hw.first);
    w.push_back(hw.second);
  }
  return make_hand_set(h.k, hc, w);
}

struct Opts {
  int k = 4, n = -1, pot = 100, stack = -1, iters = -1, check_every = -1, threads = 0, bettor = 0,
      bet_pct = 100;
  int det_threads = 0, det_iters = 2;
  double v = 0.5;
  uint64_t seed = 1;
  std::string board, bet, raise;
  bool f64_ref = false, suit_perm = false, self_sym = false, estimate_only = false;
};

// Trains to o.iters with the exploitability every o.check_every; returns the last exploitability (% pot).
double curve(OmahaSolver& s, int iters, int check_every, const char* tag) {
  double solve_s = 0, e = 0;
  while (int(s.iterations()) < iters) {
    const int step = std::min(check_every, iters - int(s.iterations()));
    const auto a = Clock::now();
    s.iterate(step);
    solve_s += secs(a, Clock::now());
    const auto b = Clock::now();
    e = s.exploitability_pct();
    std::printf("  %s it %u: exploitability %.6f%% pot, %.1f ms/it, eval %.2f s, load %s\n", tag,
                s.iterations(), e, 1e3 * solve_s / s.iterations(), secs(b, Clock::now()), load_avg().c_str());
    std::fflush(stdout);
  }
  std::printf("RESULT %s_curve iters=%u expl_pct=%.6f ms_per_it=%.2f threads=%d\n", tag, s.iterations(), e,
              1e3 * solve_s / std::max(1u, s.iterations()), s.num_threads());
  return e;
}

int fail(bool ok, const char* what) {
  std::printf("RESULT check %s %s\n", what, ok ? "pass" : "FAIL");
  return ok ? 0 : 1;
}

// ---- clairvoyance ----

int run_clairvoyance(const Opts& o) {
  const Variant var = variant_of(o.k);
  const Clairvoyance g = make_clairvoyance(var, o.bettor, o.bet_pct, o.v);
  const ActionTree tree(g.cfg);
  const double P = g.cfg.starting_pot;
  int rc = 0;
  {
    OmahaSolver s(tree, g.board, g.hands, var);
    load_closed_form(s, g);
    const double expl = s.exploitability();
    const OmahaRootValues rv = s.root_values();
    std::printf(
        "closed form: s=%.3f v=%.6f %s, bluff %.6f call %.6f value %.6f; engine: expl %.3g pot, value %.9f\n",
        g.s, g.v, g.mixed ? "mixed" : "pure", g.bluff_freq, g.call_freq, g.value_bettor, expl / P,
        rv.game_value[size_t(g.bettor)]);
    rc |= fail(std::fabs(expl) <= 1e-6 * P &&
                   std::fabs(rv.game_value[size_t(g.bettor)] - g.value_bettor) <= 1e-6 * P,
               "clairvoyance_closed_form");
  }
  OmahaSolver s(tree, g.board, g.hands, var);
  curve(s, o.iters, o.check_every, "clairvoyance");
  const OmahaRootValues rv = s.root_values();
  std::printf("RESULT clairvoyance value=%.9f closed_form=%.9f diff_pot=%.3g\n",
              rv.game_value[size_t(g.bettor)], g.value_bettor,
              (rv.game_value[size_t(g.bettor)] - g.value_bettor) / P);
  return rc;
}

// ---- lp ----

int run_lp(const Opts& o) {
  const Variant var = variant_of(o.k);
  const auto board = parse_cards(o.board);
  if (!board || board->size() != 5) {
    std::fprintf(stderr, "lp: --board must be a river board\n");
    return 2;
  }
  if (o.n < 1 || o.n > 50) {
    std::fprintf(stderr, "lp: --hands must be 1..50\n");
    return 2;
  }
  const ActionTree tree(pl_config(Street::kRiver, o.pot, o.stack, o.bet, o.raise));
  std::mt19937_64 rng(o.seed);
  const CardMask bm = mask_of(*board);
  std::array<HandSet, 2> hs = {make_set(o.k, bm, o.n, rng), make_set(o.k, bm, o.n, rng)};
  OmahaSolver s(tree, *board, hs, var);
  const RiverLp lp = solve_river_lp(s);
  if (!lp.error.empty()) {
    std::printf("RESULT lp error=\"%s\"\n", lp.error.c_str());
    return 1;
  }
  const double P = o.pot;
  load_profile(s, lp.strategy);
  const double expl_lp = s.exploitability();
  const auto cur_lp = s.current_values();
  std::printf(
      "RESULT lp nodes=%zu hands=%d/%d rows=%d/%d cols=%d/%d pivots=%d/%d seconds=%.2f v0=%.12f v1=%.12f "
      "duality_pot=%.3g lp_profile_expl_pot=%.3g cur0_minus_v0_pot=%.3g\n",
      tree.size(), s.num_hands(0), s.num_hands(1), lp.rows[0], lp.rows[1], lp.cols[0], lp.cols[1],
      lp.pivots[0], lp.pivots[1], lp.seconds, lp.value[0], lp.value[1], (lp.value[0] + lp.value[1]) / P,
      expl_lp / P, (cur_lp[0] - lp.value[0]) / P);
  int rc = fail(std::fabs(lp.value[0] + lp.value[1]) <= 1e-9 * P, "lp_duality");
  rc |= fail(std::fabs(expl_lp) <= 1e-6 * P && std::fabs(cur_lp[0] - lp.value[0]) <= 1e-6 * P,
             "lp_profile_in_engine");
  OmahaSolver c(tree, *board, hs, var);
  bool inside = true;
  while (int(c.iterations()) < o.iters) {
    c.iterate(std::min(o.check_every, o.iters - int(c.iterations())));
    const auto br = c.best_response_values();
    const auto cur = c.current_values();
    const double expl = 0.5 * (br[0] + br[1]);
    const bool in = lp.value[0] <= br[0] + 1e-6 * P && lp.value[0] >= -br[1] - 1e-6 * P;
    inside = inside && in && std::fabs(cur[0] - lp.value[0]) <= 2 * expl + 1e-6 * P;
    std::printf("  it %u: expl %.4g pot, bracket [%.9f, %.9f] %s v0*, cur0 - v0* %.3g pot\n", c.iterations(),
                expl / P, -br[1], br[0], in ? "contains" : "MISSES", (cur[0] - lp.value[0]) / P);
  }
  rc |= fail(inside, "lp_inside_cfr_bracket");
  return rc;
}

// ---- river (PV3) ----

int run_river(const Opts& o) {
  const Variant var = variant_of(o.k);
  const auto board = parse_cards(o.board);
  if (!board || board->size() != 5) {
    std::fprintf(stderr, "river: --board must be a river board\n");
    return 2;
  }
  const ActionTree tree(pl_config(Street::kRiver, o.pot, o.stack, o.bet, o.raise));
  std::mt19937_64 rng(o.seed);
  const CardMask bm = mask_of(*board);
  const SuitPerm swap_cs = {3, 1, 2, 0};
  if (o.self_sym) {
    std::vector<Card> swapped;
    for (Card c : *board) swapped.push_back(permute(c, swap_cs));
    if (mask_of(swapped) != bm) {
      std::fprintf(stderr, "river: --self-sym needs a board without clubs and spades (e.g. AhKh7h4d2d)\n");
      return 2;
    }
  }
  std::array<HandSet, 2> hs = {make_set(o.k, bm, o.n, rng), make_set(o.k, bm, o.n, rng)};
  if (o.self_sym)
    for (auto& h : hs) h = close_under(h, swap_cs);
  OmahaSolverOptions so;
  so.num_threads = o.threads;
  const auto t0 = Clock::now();
  OmahaSolver s(tree, *board, hs, var, so);
  const double P = o.pot;
  std::printf("river %s: k=%d hands=%d/%d nodes=%zu threads=%d memory_MB=%.1f setup_s=%.2f load %s\n",
              o.board.c_str(), o.k, s.num_hands(0), s.num_hands(1), tree.size(), s.num_threads(),
              double(s.memory_bytes()) / 1e6, secs(t0, Clock::now()), load_avg().c_str());
  curve(s, o.iters, o.check_every, "river");
  int rc = 0;
  const auto cur = s.current_values();
  rc |= fail(std::fabs(cur[0] + cur[1]) <= 1e-6 * P, "zero_sum");
  std::printf("RESULT zero_sum cur0_plus_cur1_pot=%.3g\n", (cur[0] + cur[1]) / P);
  {
    double worst = 0;
    int nodes = 0;
    for (uint32_t n = 0; n < tree.size(); ++n) {
      const TreeNode& nd = tree.node(n);
      if (nd.kind != NodeKind::kDecision) continue;
      int fold = -1;
      for (int a = 0; a < nd.num_children; ++a)
        if (tree.action(n, a).kind == ActionKind::kFold) fold = a;
      if (fold < 0) continue;
      const auto nuts = nut_hands(s, nd.player, *board);
      const auto st = s.average_strategy(NodeRef{n, 0});
      const int nh = s.num_hands(nd.player);
      for (int i : nuts) worst = std::max(worst, double(st[size_t(fold) * size_t(nh) + size_t(i)]));
      nodes += nuts.empty() ? 0 : 1;
    }
    std::printf("RESULT nuts_never_fold nodes=%d max_fold=%.3g\n", nodes, worst);
    rc |= fail(worst <= 1e-5, "nuts_never_fold");
  }
  if (o.f64_ref) {
    const auto a = Clock::now();
    const auto br = s.best_response_values();
    const OmahaRootValues rv = s.root_values();
    const F64Values f = f64_river_values(s);
    double ev = 0;
    for (int p = 0; p < 2; ++p)
      for (int i = 0; i < s.num_hands(p); ++i)
        ev = std::max(ev, std::fabs(double(rv.ev[size_t(p)][size_t(i)]) - f.ev[size_t(p)][size_t(i)]));
    double d = 0;
    for (int p = 0; p < 2; ++p) d = std::max({d, std::fabs(br[p] - f.br[p]), std::fabs(cur[p] - f.cur[p])});
    std::printf(
        "RESULT f64_ref br_diff_pot=%.3g/%.3g cur_diff_pot=%.3g/%.3g ev_max_diff_pot=%.3g f64_expl_pct=%.6f "
        "seconds=%.1f\n",
        (br[0] - f.br[0]) / P, (br[1] - f.br[1]) / P, (cur[0] - f.cur[0]) / P, (cur[1] - f.cur[1]) / P,
        ev / P, 100 * 0.5 * (f.br[0] + f.br[1]) / P, secs(a, Clock::now()));
    rc |= fail(d <= 1e-6 * P && ev <= 1e-5 * P, "f64_reference");
  }
  if (o.self_sym) {
    double worst = 0, ev_worst = 0;
    std::array<std::vector<int>, 2> img = {hand_map(s.hands(0), swap_cs), hand_map(s.hands(1), swap_cs)};
    for (uint32_t n = 0; n < tree.size(); ++n) {
      const TreeNode& nd = tree.node(n);
      if (nd.kind != NodeKind::kDecision) continue;
      const auto st = s.average_strategy(NodeRef{n, 0});
      const int nh = s.num_hands(nd.player);
      for (int i = 0; i < nh; ++i)
        for (int a = 0; a < nd.num_children; ++a)
          worst = std::max(worst,
                           double(std::fabs(st[size_t(a) * size_t(nh) + size_t(i)] -
                                            st[size_t(a) * size_t(nh) + size_t(img[nd.player][size_t(i)])])));
    }
    const OmahaRootValues rv = s.root_values();
    for (int p = 0; p < 2; ++p)
      for (int i = 0; i < s.num_hands(p); ++i)
        ev_worst = std::max(ev_worst, std::fabs(double(rv.ev[size_t(p)][size_t(i)]) -
                                                double(rv.ev[size_t(p)][size_t(img[size_t(p)][size_t(i)])])));
    std::printf("RESULT self_symmetry strategy_max_diff=%.3g ev_max_diff_pot=%.3g\n", worst, ev_worst / P);
    rc |= fail(worst <= 1e-3 && ev_worst <= 1e-4 * P, "self_symmetry");
  }
  if (o.suit_perm) {
    const SuitPerm pi = {2, 0, 3, 1};
    std::vector<Card> pboard;
    for (Card c : *board) pboard.push_back(permute(c, pi));
    std::array<std::vector<int>, 2> to_new;
    std::array<HandSet, 2> ps = {permute(s.hands(0), pi, &to_new[0]), permute(s.hands(1), pi, &to_new[1])};
    OmahaSolver b(tree, pboard, ps, var, so);
    curve(b, o.iters, o.check_every, "river_permuted");
    const double ea = s.exploitability_pct(), eb = b.exploitability_pct();
    const OmahaRootValues ra = s.root_values(), rb = b.root_values();
    double ev = 0;
    for (int p = 0; p < 2; ++p)
      for (int i = 0; i < s.num_hands(p); ++i)
        ev = std::max(ev, std::fabs(double(ra.ev[size_t(p)][size_t(i)]) -
                                    double(rb.ev[size_t(p)][size_t(to_new[size_t(p)][size_t(i)])])));
    std::printf("RESULT suit_permutation expl_pct=%.8f/%.8f ev_max_diff_pot=%.3g\n", ea, eb, ev / P);
    rc |= fail(std::fabs(ea - eb) <= 1e-3 * ea + 1e-5 && ev <= 1e-3 * P, "suit_permutation");
  }
  std::printf("RESULT river_done peak_rss_MB=%.1f load %s\n", peak_rss_mb(), load_avg().c_str());
  return rc;
}

// ---- turn (PV4) ----

int run_turn(const Opts& o) {
  const Variant var = variant_of(o.k);
  const auto board = parse_cards(o.board);
  if (!board || board->size() != 4) {
    std::fprintf(stderr, "turn: --board must be a turn board\n");
    return 2;
  }
  const ActionTree tree(pl_config(Street::kTurn, o.pot, o.stack, o.bet, o.raise));
  std::mt19937_64 rng(o.seed);
  const CardMask bm = mask_of(*board);
  std::array<HandSet, 2> hs = {make_set(o.k, bm, o.n, rng), make_set(o.k, bm, o.n, rng)};
  const double inputs_mb = double(hs[0].size() + hs[1].size()) * 72.0 / 1e6;
  int rc = 0;
  uint64_t hash_a = 0;
  {
    OmahaSolverOptions so;
    so.num_threads = o.threads;
    const OmahaMemory est = OmahaSolver::estimate_memory(tree, {hs[0].size(), hs[1].size()}, o.k, o.threads);
    std::printf(
        "RESULT estimate nodes=%zu hands=%d/%d strategies_MB=%.1f workspace_MB=%.1f scratch_MB=%.1f "
        "subsets_MB=%.1f ranks_MB=%.1f total_MB=%.1f\n",
        tree.size(), hs[0].size(), hs[1].size(), double(est.strategies) / 1e6, double(est.workspace) / 1e6,
        double(est.scratch) / 1e6, double(est.subsets) / 1e6, double(est.ranks) / 1e6,
        double(est.total()) / 1e6);
    std::fflush(stdout);
    if (o.estimate_only) return 0;
    const auto t0 = Clock::now();
    OmahaSolver s(tree, *board, hs, var, so);
    const double built = double(s.memory_bytes()) / 1e6;
    const double exact = double(s.memory_at_threads(s.num_threads()).total()) / 1e6;
    std::printf("turn %s: k=%d hands=%d/%d nodes=%zu threads=%d setup_s=%.1f load %s\n", o.board.c_str(), o.k,
                s.num_hands(0), s.num_hands(1), tree.size(), s.num_threads(), secs(t0, Clock::now()),
                load_avg().c_str());
    std::printf(
        "RESULT memory estimate_MB=%.1f (bound) exact_MB=%.1f built_MB=%.1f strategies_MB=%.1f "
        "inputs_MB=%.1f "
        "rss_after_build_MB=%.1f\n",
        double(est.total()) / 1e6, exact, built, double(s.strategy_bytes()) / 1e6, inputs_mb, peak_rss_mb());
    rc |= fail(std::fabs(exact - built) <= 1e-6 * built, "estimate_exact_equals_build");
    if (o.det_threads > 0) {
      s.iterate(o.det_iters);
      hash_a = state_hash(s);
      std::printf("RESULT determinism threads=%d iters=%d hash=%016llx\n", s.num_threads(), o.det_iters,
                  (unsigned long long)hash_a);
    }
    curve(s, o.iters, o.check_every, "turn");
    const double rss = peak_rss_mb();
    std::printf("RESULT turn_memory peak_rss_MB=%.1f built_plus_inputs_MB=%.1f ratio=%.3f\n", rss,
                built + inputs_mb, rss / (built + inputs_mb));
    if (built >= 500)  // below that the process's own footprint dominates
      rc |= fail(std::fabs(rss / (built + inputs_mb) - 1) <= 0.10, "rss_within_10pct");
  }
  if (o.det_threads > 0) {
    OmahaSolverOptions so;
    so.num_threads = o.det_threads;
    OmahaSolver s(tree, *board, hs, var, so);
    s.iterate(o.det_iters);
    const uint64_t hash_b = state_hash(s);
    std::printf("RESULT determinism threads=%d iters=%d hash=%016llx\n", s.num_threads(), o.det_iters,
                (unsigned long long)hash_b);
    rc |= fail(hash_a == hash_b, "thread_count_determinism");
  }
  std::printf("RESULT turn_done peak_rss_MB=%.1f load %s\n", peak_rss_mb(), load_avg().c_str());
  return rc;
}

}  // namespace

int run_main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: plo_validate clairvoyance|lp|river|turn [options] | --smoke\n");
    return 2;
  }
  const std::string cmd = argv[1];
  Opts o;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--k")
      o.k = std::atoi(next().c_str());
    else if (a == "--hands")
      o.n = std::atoi(next().c_str());
    else if (a == "--board")
      o.board = next();
    else if (a == "--pot")
      o.pot = std::atoi(next().c_str());
    else if (a == "--stack")
      o.stack = std::atoi(next().c_str());
    else if (a == "--bet")
      o.bet = next();
    else if (a == "--raise")
      o.raise = next();
    else if (a == "--iters")
      o.iters = std::atoi(next().c_str());
    else if (a == "--check-every")
      o.check_every = std::atoi(next().c_str());
    else if (a == "--threads")
      o.threads = std::atoi(next().c_str());
    else if (a == "--seed")
      o.seed = std::strtoull(next().c_str(), nullptr, 10);
    else if (a == "--bettor")
      o.bettor = std::atoi(next().c_str());
    else if (a == "--bet-pct")
      o.bet_pct = std::atoi(next().c_str());
    else if (a == "--v")
      o.v = std::atof(next().c_str());
    else if (a == "--determinism")
      o.det_threads = std::atoi(next().c_str());
    else if (a == "--det-iters")
      o.det_iters = std::atoi(next().c_str());
    else if (a == "--f64-ref")
      o.f64_ref = true;
    else if (a == "--suit-perm")
      o.suit_perm = true;
    else if (a == "--self-sym")
      o.self_sym = true;
    else if (a == "--estimate-only")
      o.estimate_only = true;
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (o.k != 2 && (o.k < 4 || o.k > 6)) {
    std::fprintf(stderr, "--k must be 2, 4, 5 or 6\n");
    return 2;
  }
  auto dflt = [](int& x, int v) {
    if (x < 0) x = v;
  };
  auto dflt_s = [](std::string& x, const char* v) {
    if (x.empty()) x = v;
  };
  if (cmd == "--smoke") {
    int rc = 0;
    Opts c;
    c.iters = 200, c.check_every = 100;
    rc |= run_clairvoyance(c);
    Opts l;
    l.board = "Th8h4s3c2h", l.n = 8, l.stack = 300, l.bet = "pot", l.raise = "pot", l.iters = 400,
    l.check_every = 200;
    rc |= run_lp(l);
    Opts r;
    r.board = "AhKh7h4d2d", r.n = 300, r.stack = 400, r.bet = "50%,pot", r.raise = "pot", r.iters = 100;
    r.check_every = 50, r.threads = 2, r.f64_ref = r.suit_perm = r.self_sym = true;
    rc |= run_river(r);
    Opts t;
    t.board = "Jc8d5d2s", t.n = 60, t.stack = 300, t.bet = "pot", t.raise = "", t.iters = 4,
    t.check_every = 2;
    t.threads = 2, t.det_threads = 3;
    rc |= run_turn(t);
    return rc;
  }
  if (cmd == "clairvoyance") {
    dflt(o.iters, 2000), dflt(o.check_every, 500);
    return run_clairvoyance(o);
  }
  if (cmd == "lp") {
    dflt_s(o.board, "Th8h4s3c2h"), dflt(o.n, 20), dflt(o.stack, 1000), dflt_s(o.bet, "50%,pot");
    dflt_s(o.raise, "pot"), dflt(o.iters, 2000), dflt(o.check_every, 500);
    return run_lp(o);
  }
  if (cmd == "river") {
    dflt_s(o.board, "Th8h4s3c2h"), dflt(o.n, 0), dflt(o.stack, 1000), dflt_s(o.bet, "50%,pot");
    dflt_s(o.raise, "pot"), dflt(o.iters, 300), dflt(o.check_every, 25);
    return run_river(o);
  }
  if (cmd == "turn") {
    dflt_s(o.board, "Jc8d5d2s"), dflt(o.n, 0), dflt(o.stack, 400), dflt_s(o.bet, "pot");
    dflt_s(o.raise, "pot"), dflt(o.iters, 100), dflt(o.check_every, 10);
    return run_turn(o);
  }
  std::fprintf(stderr, "unknown subcommand %s\n", cmd.c_str());
  return 2;
}

int main(int argc, char** argv) {
  try {
    return run_main(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "plo_validate: %s\n", e.what());
    return 2;
  }
}
