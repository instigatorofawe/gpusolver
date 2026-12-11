// plo_solve: the K-card exact engine (PL4, docs/design/pl4.md §8): terminal-kernel throughput and OmahaSolver runs.
//
//   plo_solve --kernels [--k 4] [--hands N] [--reps R] [--board CARDS]
//       k_fold / k_showdown on one river board, both lists of N hands (0 = every live hand), random reach with
//       20% zeros: ns per (traverser hand, terminal), best of R calls each.
//   plo_solve [--k 4] [--board CARDS] [--hands N] [--pot P] [--stack S] [--bet SIZES] [--raise SIZES]
//             [--iters N] [--check-every N] [--threads T] [--seed S]
//       Pot-limit tree from the board's street (3, 4 or 5 cards), N random hands per side (0 = every live hand,
//       weight 1), DCFR for --iters iterations with the exploitability every --check-every: ms per iteration,
//       memory, exploitability (% pot).
//   plo_solve --smoke     a few iterations of a small PLO4 river and turn (CTest).

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver_omaha.hpp"

using namespace gs;
using Clock = std::chrono::steady_clock;

namespace {

double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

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

// Solves: k = 2 is hold'em (the PV1 engine), 4..6 Omaha; k = 3 has no variant (kernels only).
Variant variant_of(int k) {
  return k == 2 ? Variant::kNlhe : k == 4 ? Variant::kPlo4 : k == 5 ? Variant::kPlo5 : Variant::kPlo6;
}

int run_kernels(int k, const std::vector<Card>& board, int n, int reps, uint64_t seed) {
  if (board.size() != 5) {
    std::fprintf(stderr, "--kernels needs a river board\n");
    return 2;
  }
  std::mt19937_64 rng(seed);
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const auto t0 = Clock::now();
  const HandSet h0 = make_set(k, bm, n, rng), h1 = make_set(k, bm, n, rng);
  const SubsetIndex ix(h0, h1);
  const OmahaRiverRanks rk(true, h0, h1, {{board[0], board[1], board[2], board[3], board[4]}});
  const auto t1 = Clock::now();
  std::vector<float> reach(size_t(h1.size())), out(size_t(h0.size()));
  std::uniform_real_distribution<float> u(0.f, 1.f);
  for (float& r : reach) r = u(rng) < 0.2f ? 0.f : u(rng);
  TerminalScratch ts;
  ts.reserve(ix.num_bins(), h0.size(), h1.size());
  double best_f = 1e30, best_s = 1e30;
  for (int r = 0; r < reps; ++r) {
    auto a = Clock::now();
    k_fold(ix, h0, h1, 0, bm, reach.data(), 1.0, out.data(), ts);
    auto b = Clock::now();
    k_showdown(ix, rk, 0, 0, reach.data(), 1.0, 0.0, out.data(), ts);
    auto c = Clock::now();
    best_f = std::min(best_f, secs(a, b));
    best_s = std::min(best_s, secs(b, c));
  }
  std::printf("RESULT kernels k=%d hands=%d/%d bins=%u groups=%d setup_s=%.3f fold_ms=%.3f showdown_ms=%.3f "
              "fold_ns_per_hand=%.2f showdown_ns_per_hand=%.2f\n",
              k, h0.size(), h1.size(), ix.num_bins(), rk.num_groups(0), secs(t0, t1), best_f * 1e3, best_s * 1e3,
              best_f * 1e9 / h0.size(), best_s * 1e9 / h0.size());
  return 0;
}

TreeConfig pl_config(Street st, int pot, int stack, const std::string& bet, const std::string& raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s) c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

int run_solve(int k, const std::vector<Card>& board, int n, int pot, int stack, const std::string& bet,
              const std::string& raise, int iters, int check_every, int threads, uint64_t seed, bool quiet = false) {
  const Street st = board.size() == 3 ? Street::kFlop : board.size() == 4 ? Street::kTurn : Street::kRiver;
  const ActionTree tree(pl_config(st, pot, stack, bet, raise));
  std::mt19937_64 rng(seed);
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const auto t0 = Clock::now();
  std::array<HandSet, 2> hs = {make_set(k, bm, n, rng), make_set(k, bm, n, rng)};
  OmahaSolverOptions o;
  o.num_threads = threads;
  OmahaSolver s(tree, board, hs, variant_of(k), o);
  const auto t1 = Clock::now();
  if (!quiet)
    std::printf("spot: k=%d street=%d hands=%d/%d nodes=%zu threads=%d strategy_MB=%.1f memory_MB=%.1f setup_s=%.2f\n",
                k, street_index(st), s.num_hands(0), s.num_hands(1), tree.size(), s.num_threads(),
                double(s.strategy_bytes()) / 1e6, double(s.memory_bytes()) / 1e6, secs(t0, t1));
  double solve_s = 0, expl = 0;
  while (int(s.iterations()) < iters) {
    const int step = std::min(check_every, iters - int(s.iterations()));
    const auto a = Clock::now();
    s.iterate(step);
    solve_s += secs(a, Clock::now());
    expl = s.exploitability_pct();
    if (!quiet)
      std::printf("  it %u: exploitability %.4f%% pot, %.1f ms/it\n", s.iterations(), expl,
                  1e3 * solve_s / s.iterations());
  }
  std::printf("RESULT solve k=%d street=%d hands=%d/%d threads=%d iters=%u ms_per_it=%.2f expl_pct=%.5f "
              "memory_MB=%.1f\n",
              k, street_index(st), s.num_hands(0), s.num_hands(1), s.num_threads(), s.iterations(),
              1e3 * solve_s / std::max(1u, s.iterations()), expl, double(s.memory_bytes()) / 1e6);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int k = 4, n = 0, reps = 5, pot = 100, stack = 1000, iters = 200, check_every = 50, threads = 0;
  uint64_t seed = 1;
  std::string board_s = "Th8h4s3c2h", bet = "50%,pot", raise = "pot";
  bool kernels = false, smoke = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--kernels") kernels = true;
    else if (a == "--smoke") smoke = true;
    else if (a == "--k") k = std::atoi(next().c_str());
    else if (a == "--hands") n = std::atoi(next().c_str());
    else if (a == "--reps") reps = std::atoi(next().c_str());
    else if (a == "--board") board_s = next();
    else if (a == "--pot") pot = std::atoi(next().c_str());
    else if (a == "--stack") stack = std::atoi(next().c_str());
    else if (a == "--bet") bet = next();
    else if (a == "--raise") raise = next();
    else if (a == "--iters") iters = std::atoi(next().c_str());
    else if (a == "--check-every") check_every = std::atoi(next().c_str());
    else if (a == "--threads") threads = std::atoi(next().c_str());
    else if (a == "--seed") seed = std::strtoull(next().c_str(), nullptr, 10);
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (smoke) {
    int rc = run_solve(4, *parse_cards("Kh9h4c2d7h"), 300, 100, 500, "pot", "pot", 4, 2, 2, 1, true);
    rc |= run_solve(4, *parse_cards("Qd8s5s2h"), 60, 60, 300, "pot", "", 2, 2, 3, 1, true);
    rc |= run_solve(2, *parse_cards("Kh9h4c2d7h"), 60, 100, 500, "pot", "pot", 2, 2, 1, 1, true);  // hold'em, K = 2
    return rc;
  }
  const auto board = parse_cards(board_s);
  if (!board || board->size() < 3 || board->size() > 5 || k < 2 || k > 6) {
    std::fprintf(stderr, "bad --board or --k\n");
    return 2;
  }
  if (kernels) return run_kernels(k, *board, n, reps, seed);
  if (k == 3) {
    std::fprintf(stderr, "--k 3 is for --kernels only (no 3-card variant to solve)\n");
    return 2;
  }
  return run_solve(k, *board, n, pot, stack, bet, raise, iters, std::max(1, check_every), threads, seed);
}
