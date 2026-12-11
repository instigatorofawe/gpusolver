// PL4k: the batched exact terminal kernel (docs/design/pl4k.md). K1: k_terminals' outputs are bitwise those of
// PL4's k_fold / k_showdown for every task of random batches (shared and distinct reach rows, zero rows, folds on
// flop / turn / river, showdowns raked and unraked, K = 2..6, the showdown-order cache across boards and rank
// objects, scratches with fewer lanes). K2: OmahaSolver with batched terminals is bitwise the one-terminal path.

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

// n random K-card hands of `pool` (shuffled), weights in (0.05, 1].
HandSet pick(int k, std::vector<HoleCards> pool, int n, std::mt19937_64& rng) {
  std::shuffle(pool.begin(), pool.end(), rng);
  pool.resize(std::min(pool.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(pool.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(k, pool, w);
}

std::vector<HoleCards> live_pool(int k, CardMask dead, size_t n, std::mt19937_64& rng) {
  std::vector<HoleCards> live;
  HandSpace(k).for_each_live(dead, [&](HandIndex, const HoleCards& h) { live.push_back(h); });
  std::shuffle(live.begin(), live.end(), rng);
  live.resize(std::min(live.size(), n));
  return live;
}

std::array<Card, 5> random_board(std::mt19937_64& rng) {
  std::vector<Card> d(kNumCards);
  for (int c = 0; c < kNumCards; ++c) d[size_t(c)] = Card(c);
  std::shuffle(d.begin(), d.end(), rng);
  return {d[0], d[1], d[2], d[3], d[4]};
}

bool same_bits(const std::vector<float>& a, const std::vector<float>& b) {
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

struct KernelCase {
  int k;
  bool exactly_two;
  int n;
};

// One (k, board): random batches through one scratch, each task against k_fold / k_showdown alone.
int check_batches(const KernelCase& kc, const std::array<Card, 5>& board, uint64_t seed, TerminalScratch& bs,
                  std::optional<OmahaRiverRanks>& rk_slot) {
  std::mt19937_64 rng(seed);
  const CardMask flop = card_bit(board[0]) | card_bit(board[1]) | card_bit(board[2]);
  const auto pool = live_pool(kc.k, flop, size_t(kc.n) * 3 / 2, rng);
  const HandSet h0 = pick(kc.k, pool, kc.n, rng), h1 = pick(kc.k, pool, kc.n * 9 / 10, rng);
  const SubsetIndex ix(h0, h1);
  CHECK_EQ(ix.has_ids16(), kc.k <= 4);
  rk_slot.reset();
  rk_slot.emplace(kc.exactly_two, h0, h1, std::vector<std::array<Card, 5>>{board});
  const OmahaRiverRanks& rk = *rk_slot;
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  TerminalScratch ref_s;
  std::uniform_real_distribution<float> u(0.f, 1.f);
  int checked = 0;
  for (int trav = 0; trav < 2; ++trav) {
    const HandSet& t = *hs[size_t(trav)];
    const HandSet& o = *hs[size_t(1 - trav)];
    // Reach rows: random with 20% zeros, all zero, all ones, sparse (80% zeros).
    std::vector<std::vector<float>> rows(6, std::vector<float>(size_t(o.size())));
    for (size_t r = 0; r < rows.size(); ++r)
      for (float& x : rows[r]) {
        const float z = r == 3 ? 0.8f : 0.2f;
        x = r == 1 ? 0.f : r == 2 ? 1.f : (u(rng) < z ? 0.f : u(rng));
      }
    for (int rep = 0; rep < 24; ++rep) {
      // Street of the batch: river (showdowns allowed) or a fold-only flop / turn batch.
      const int nb = rep % 4 == 0 ? 3 : rep % 4 == 1 ? 4 : 5;
      CardMask bm = 0;
      for (int c = 0; c < nb; ++c) bm |= card_bit(board[size_t(c)]);
      const int ntask = 1 + int(rng() % 7);
      std::vector<std::vector<float>> outs(size_t(ntask), std::vector<float>(size_t(t.size()), -7.f));
      std::vector<TerminalTask> tasks;
      for (int q = 0; q < ntask; ++q) {
        TerminalTask tk;
        tk.reach = rows[rng() % rows.size()].data();
        tk.out = outs[size_t(q)].data();
        tk.payoff = 0.25 + 0.5 * u(rng) * ((rng() & 1) ? 1 : -1);
        tk.showdown = nb == 5 && (rng() % 3) != 0;
        tk.rake_pay = tk.showdown && (rng() & 1) ? -0.03 * u(rng) : 0.0;
        tasks.push_back(tk);
      }
      k_terminals(ix, t, o, nb == 5 ? &rk : nullptr, trav, nb == 5 ? 0 : -1, bm, tasks, bs);
      for (int q = 0; q < ntask; ++q) {
        const TerminalTask& tk = tasks[size_t(q)];
        std::vector<float> ref(size_t(t.size()), -9.f);
        if (tk.showdown) k_showdown(ix, rk, trav, 0, tk.reach, tk.payoff, tk.rake_pay, ref.data(), ref_s);
        else k_fold(ix, t, o, trav, bm, tk.reach, tk.payoff, ref.data(), ref_s);
        if (!same_bits(ref, outs[size_t(q)])) {
          CHECK(same_bits(ref, outs[size_t(q)]));
          std::fprintf(stderr, "  k=%d trav=%d rep=%d task %d of %d (%s) differs\n", kc.k, trav, rep, q, ntask,
                       tk.showdown ? "showdown" : "fold");
          return checked;
        }
        ++checked;
      }
    }
  }
  return checked;
}

}  // namespace

// K1 (pl4k.md §4).
TEST(plo_kernels_batched_bitwise) {
  const KernelCase cases[] = {{2, false, 600}, {3, true, 800}, {4, true, 1500}, {5, true, 900}, {6, true, 600}};
  std::mt19937_64 rng(4242);
  int total = 0;
  for (const KernelCase& kc : cases) {
    // One scratch through several boards (the order cache is rebuilt per board / rank object), and one with a
    // single lane (every batch split into chunks).
    TerminalScratch shared, narrow;
    for (int b = 0; b < 3; ++b) {
      std::optional<OmahaRiverRanks> slot;  // destroyed and re-made at one address per board
      const auto board = random_board(rng);
      total += check_batches(kc, board, rng(), shared, slot);
    }
    std::optional<OmahaRiverRanks> slot;
    {
      // A scratch reserved for one lane and one showdown lane: batches run as several chunks.
      std::mt19937_64 r2(rng());
      const auto board = random_board(r2);
      const CardMask flop = card_bit(board[0]) | card_bit(board[1]) | card_bit(board[2]);
      const auto pool = live_pool(kc.k, flop, 64, r2);
      const HandSet h = pick(kc.k, pool, 32, r2);
      const SubsetIndex ix(h, h);
      narrow.reserve_batch(ix, 1, 1, 1, 1, true);
      CHECK_EQ(narrow.lanes, 1);
      total += check_batches(kc, board, r2(), narrow, slot);
    }
  }
  std::printf("  %d batched outputs bitwise equal to the single-terminal kernels\n", total);
  CHECK(total > 1000);
}

// The lane caps (pl4k.md §3.1).
TEST(plo_kernels_lane_cap) {
  CHECK_EQ(terminal_lane_cap(2), 4);
  CHECK_EQ(terminal_lane_cap(4), 4);
  CHECK_EQ(terminal_lane_cap(5), 2);
  CHECK_EQ(terminal_lane_cap(6), 2);
}

namespace {

TreeConfig pl_cfg(Street st, int pot, int stack, const char* bet, const char* raise) {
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

uint64_t hash_state(OmahaSolver& s) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) {
    for (int b = 0; b < 8; ++b) {
      h ^= (x >> (8 * b)) & 0xFF;
      h *= 1099511628211ull;
    }
  };
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) mix(std::bit_cast<uint32_t>(row[i]));
  }
  const auto br = s.best_response_values();
  mix(std::bit_cast<uint64_t>(br[0]));
  mix(std::bit_cast<uint64_t>(br[1]));
  const auto cur = s.current_values();
  mix(std::bit_cast<uint64_t>(cur[0]));
  mix(std::bit_cast<uint64_t>(cur[1]));
  mix(std::bit_cast<uint64_t>(s.exploitability()));
  const OmahaRootValues rv = s.root_values();
  for (int p = 0; p < 2; ++p)
    for (float v : rv.ev[size_t(p)]) mix(std::bit_cast<uint32_t>(v));
  return h;
}

// K2 for one spot: batch on / off at each thread count, all equal.
void check_solver(const TreeConfig& cfg, const char* board_s, Variant v, std::array<int, 2> n, uint64_t seed,
                  int iters, std::vector<int> threads) {
  const ActionTree tree(cfg);
  const auto board = *parse_cards(board_s);
  const int k = hole_cards(v);
  std::mt19937_64 rng(seed);
  const auto pool = live_pool(k, mask_of(board), size_t(std::max(n[0], n[1])) * 3 / 2, rng);
  const std::array<HandSet, 2> hs = {pick(k, pool, n[0], rng), pick(k, pool, n[1], rng)};
  uint64_t first = 0;
  for (int t : threads)
    for (bool batch : {false, true}) {
      OmahaSolverOptions o;
      o.num_threads = t;
      o.batch_terminals = batch;
      OmahaSolver s(tree, board, hs, v, o);
      s.iterate(iters);
      const uint64_t h = hash_state(s);
      if (first == 0) first = h;
      if (h != first) {
        CHECK_EQ(h, first);
        std::fprintf(stderr, "  %s %s threads=%d batch=%d: state differs\n", board_s, std::string(variant_name(v)).c_str(),
                     s.num_threads(), batch ? 1 : 0);
      }
    }
  std::printf("  %s %s %d/%d hands: state %016llx equal over %zu thread counts, batched and not\n", board_s,
              std::string(variant_name(v)).c_str(), hs[0].size(), hs[1].size(), (unsigned long long)first, threads.size());
}

}  // namespace

// K2 (pl4k.md §4).
TEST(plo_kernels_solver_bitwise) {
  check_solver(pl_cfg(Street::kRiver, 100, 1000, "50%,pot", "pot"), "Th8h4s3c2h", Variant::kPlo4, {2500, 2200}, 1,
               8, {1, 3});
  TreeConfig raked = pl_cfg(Street::kRiver, 40, 200, "33%,pot", "pot");
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  check_solver(raked, "Kh9h4c2d7h", Variant::kPlo4, {1500, 1300}, 2, 8, {1, 4});
  check_solver(pl_cfg(Street::kTurn, 60, 300, "pot", "pot"), "Jc8d5d2s", Variant::kPlo4, {220, 200}, 3, 5, {1, 3});
  TreeConfig raked_turn = pl_cfg(Street::kTurn, 60, 300, "pot", "");
  raked_turn.rake_rate = 0.05;
  raked_turn.rake_cap = 2;
  check_solver(raked_turn, "Kd9c4c2h", Variant::kPlo4, {150, 170}, 4, 4, {2});
  check_solver(pl_cfg(Street::kFlop, 60, 120, "pot", ""), "Jc8d5d", Variant::kPlo4, {30, 25}, 5, 2, {1, 3});
  check_solver(pl_cfg(Street::kRiver, 100, 300, "pot", "pot"), "As7d7c3h2s", Variant::kPlo5, {700, 800}, 6, 6,
               {1, 2});
  check_solver(pl_cfg(Street::kRiver, 100, 500, "50%,pot", "pot"), "Qs9d6c3h2h", Variant::kNlhe, {500, 450}, 7, 10,
               {1, 3});
  check_solver(pl_cfg(Street::kTurn, 100, 300, "75%", ""), "Ks9h4c2d", Variant::kNlhe, {300, 280}, 8, 6, {1, 2});
}

// M1: the batched scratch is in memory() and estimate_memory() (exact with the exact bin count) for both settings.
TEST(plo_kernels_estimate_memory) {
  std::mt19937_64 rng(9);
  for (const bool batch : {true, false})
    for (const char* b : {"Th8h4s3c2h", "Jc8d5d2s"}) {
      const auto board = *parse_cards(b);
      const Street st = board.size() == 5 ? Street::kRiver : Street::kTurn;
      const ActionTree tree(pl_cfg(st, 60, 300, "pot", "pot"));
      const auto pool = live_pool(4, mask_of(board), 900, rng);
      const std::array<HandSet, 2> hs = {pick(4, pool, 600, rng), pick(4, pool, 500, rng)};
      for (int threads : {1, 3}) {
        OmahaSolverOptions o;
        o.num_threads = threads;
        o.batch_terminals = batch;
        const OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
        const OmahaMemory got = s.memory();
        const OmahaMemory est = OmahaSolver::estimate_memory(tree, {600, 500}, 4, threads,
                                                             SubsetIndex::count_bins(hs[0], hs[1]), batch);
        CHECK_EQ(est.scratch, got.scratch);
        CHECK_EQ(est.subsets, got.subsets);
        CHECK_EQ(est.total(), got.total());
        CHECK(OmahaSolver::estimate_memory(tree, {600, 500}, 4, threads, 0, batch).total() >= got.total());
      }
    }
}
