// plo_solve: the K-card exact engine (PL4, docs/design/pl4.md §8): terminal-kernel throughput and OmahaSolver runs.
//
//   plo_solve --kernels [--k 4] [--hands N] [--reps R] [--board CARDS]
//       k_fold / k_showdown on one river board, both lists of N hands (0 = every live hand), random reach with
//       20% zeros: ns per (traverser hand, terminal), best of R calls each. --lanes L (PL4k) also times
//       k_terminals with L distinct reach rows (fold-only and showdown-only batches) and checks its outputs bitwise;
//       --copy-ids: the showdown order with its own copy of the subset ids (TerminalScratch::copy_ids).
//   plo_solve [--k 4] [--board CARDS] [--hands N] [--pot P] [--stack S] [--bet SIZES] [--raise SIZES]
//             [--iters N] [--check-every N] [--threads T] [--seed S]
//       Pot-limit tree from the board's street (3, 4 or 5 cards), N random hands per side (0 = every live hand,
//       weight 1), DCFR for --iters iterations with the exploitability every --check-every: ms per iteration,
//       memory, exploitability (% pot). --no-batch: PL4's one-terminal-per-call kernels (PL4k's A/B);
//       --hash: the state hash (regrets, cumulative strategies, best-response values) after the run.
//   plo_solve --smoke     a few iterations of a small PLO4 river and turn (CTest).

#include <bit>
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

int run_kernels(int k, const std::vector<Card>& board, int n, int reps, uint64_t seed, int lanes, bool copy_ids) {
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
  if (lanes <= 0) return 0;

  // PL4k (docs/design/pl4k.md §5): k_terminals with L distinct reach rows; fold-only and showdown-only batches,
  // ns per (traverser hand, terminal); outputs checked bitwise against k_fold / k_showdown.
  std::vector<std::vector<float>> rows(size_t(lanes), std::vector<float>(size_t(h1.size())));
  std::vector<std::vector<float>> outs(size_t(lanes), std::vector<float>(size_t(h0.size())));
  for (auto& row : rows)
    for (float& r : row) r = u(rng) < 0.2f ? 0.f : u(rng);
  auto batch = [&](bool showdown) {
    std::vector<TerminalTask> t(static_cast<size_t>(lanes));
    for (int l = 0; l < lanes; ++l)
      t[size_t(l)] = {rows[size_t(l)].data(), outs[size_t(l)].data(), 0.5 + 0.1 * l, 0.0, showdown};
    return t;
  };
  const auto tf = batch(false), tsd = batch(true);
  TerminalScratch bs;
  bs.copy_ids = copy_ids;
  bs.reserve_batch(ix, h0.size(), h1.size(), lanes, lanes, true);
  const auto c0 = Clock::now();
  k_terminals(ix, h0, h1, &rk, 0, 0, bm, tsd, bs);  // builds the showdown order
  const double cold = secs(c0, Clock::now());
  double bf = 1e30, bsd = 1e30;
  for (int r = 0; r < reps; ++r) {
    auto a = Clock::now();
    k_terminals(ix, h0, h1, &rk, 0, 0, bm, tf, bs);
    auto b = Clock::now();
    k_terminals(ix, h0, h1, &rk, 0, 0, bm, tsd, bs);
    auto c = Clock::now();
    bf = std::min(bf, secs(a, b));
    bsd = std::min(bsd, secs(b, c));
  }
  // Bitwise check against the single-terminal kernels.
  bool same = true;
  for (int pass = 0; pass < 2; ++pass) {
    const auto& tasks = pass == 0 ? tf : tsd;
    k_terminals(ix, h0, h1, &rk, 0, 0, bm, tasks, bs);
    for (int l = 0; l < lanes; ++l) {
      if (pass == 0) k_fold(ix, h0, h1, 0, bm, rows[size_t(l)].data(), tasks[size_t(l)].payoff, out.data(), ts);
      else k_showdown(ix, rk, 0, 0, rows[size_t(l)].data(), tasks[size_t(l)].payoff, 0.0, out.data(), ts);
      same = same && std::memcmp(out.data(), outs[size_t(l)].data(), out.size() * sizeof(float)) == 0;
    }
  }
  const double per = 1e9 / (double(h0.size()) * lanes);
  std::printf("RESULT lanes k=%d lanes=%d cap=%d copy_ids=%d fold_ms=%.3f showdown_ms=%.3f showdown_cold_ms=%.3f "
              "fold_ns_per_hand_terminal=%.2f showdown_ns_per_hand_terminal=%.2f order_ms=%.3f bitwise=%d\n",
              k, lanes, terminal_lane_cap(k), copy_ids ? 1 : 0, bf * 1e3, bsd * 1e3, cold * 1e3, bf * per, bsd * per,
              (cold - bsd) * 1e3, same ? 1 : 0);
  return same ? 0 : 1;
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

// FNV-1a over every regret and cumulative-strategy row and the best-response values (pl4v.md's state_hash).
uint64_t state_hash(OmahaSolver& s) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) {
    for (int b = 0; b < 8; ++b) {
      h ^= (x >> (8 * b)) & 0xFF;
      h *= 1099511628211ull;
    }
  };
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& nd = s.tree().node(r.node);
    const size_t len = size_t(nd.num_children) * size_t(s.row_stride(nd.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) mix(std::bit_cast<uint32_t>(row[i]));
  }
  const auto br = s.best_response_values();
  mix(std::bit_cast<uint64_t>(br[0]));
  mix(std::bit_cast<uint64_t>(br[1]));
  return h;
}

int run_solve(int k, const std::vector<Card>& board, int n, int pot, int stack, const std::string& bet,
              const std::string& raise, int iters, int check_every, int threads, uint64_t seed, bool quiet = false,
              bool batch = true, bool hash = false) {
  const Street st = board.size() == 3 ? Street::kFlop : board.size() == 4 ? Street::kTurn : Street::kRiver;
  const ActionTree tree(pl_config(st, pot, stack, bet, raise));
  std::mt19937_64 rng(seed);
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const auto t0 = Clock::now();
  std::array<HandSet, 2> hs = {make_set(k, bm, n, rng), make_set(k, bm, n, rng)};
  OmahaSolverOptions o;
  o.num_threads = threads;
  o.batch_terminals = batch;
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
  std::printf("RESULT solve k=%d street=%d hands=%d/%d threads=%d batch=%d iters=%u ms_per_it=%.2f expl_pct=%.5f "
              "memory_MB=%.1f\n",
              k, street_index(st), s.num_hands(0), s.num_hands(1), s.num_threads(), batch ? 1 : 0, s.iterations(),
              1e3 * solve_s / std::max(1u, s.iterations()), expl, double(s.memory_bytes()) / 1e6);
  if (hash) std::printf("RESULT hash %016llx expl_bits=%a\n", (unsigned long long)state_hash(s), expl);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int k = 4, n = 0, reps = 5, lanes = 0, pot = 100, stack = 1000, iters = 200, check_every = 50, threads = 0;
  uint64_t seed = 1;
  std::string board_s = "Th8h4s3c2h", bet = "50%,pot", raise = "pot";
  bool kernels = false, smoke = false, batch = true, hash = false, copy_ids = false;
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
    else if (a == "--no-batch") batch = false;
    else if (a == "--hash") hash = true;
    else if (a == "--copy-ids") copy_ids = true;
    else if (a == "--k") k = std::atoi(next().c_str());
    else if (a == "--hands") n = std::atoi(next().c_str());
    else if (a == "--reps") reps = std::atoi(next().c_str());
    else if (a == "--lanes") lanes = std::atoi(next().c_str());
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
  if (kernels) return run_kernels(k, *board, n, reps, seed, lanes, copy_ids);
  if (k == 3) {
    std::fprintf(stderr, "--k 3 is for --kernels only (no 3-card variant to solve)\n");
    return 2;
  }
  return run_solve(k, *board, n, pot, stack, bet, raise, iters, std::max(1, check_every), threads, seed, false, batch,
                   hash);
}
