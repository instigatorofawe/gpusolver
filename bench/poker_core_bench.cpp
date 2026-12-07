// poker_core_bench (docs/design/mc2.md §5): single-thread cost of the gs_poker primitives the MCCFR
// traversal calls per deal: 7-card ranks (gs::hand_eval against OMPEval called directly, the heads-up
// engine's code path), Waugh hand indices for each street, N-seat pot settlement, and a whole 6-max deal.
// Usage: poker_core_bench [millions of operations per measurement, default 20]
#include <omp/HandEvaluator.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/showdown.hpp"

namespace {

using Clock = std::chrono::steady_clock;

// 7 distinct cards per entry: hole 0, hole 1, board 0..4.
std::vector<std::array<gs::Card, 7>> make_hands(size_t n, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<std::array<gs::Card, 7>> out(n);
  std::array<gs::Card, 52> deck{};
  for (int i = 0; i < 52; ++i) deck[size_t(i)] = gs::Card(i);
  for (auto& h : out) {
    for (int i = 0; i < 7; ++i) {
      const size_t j = size_t(i) + size_t(rng() % uint64_t(52 - i));
      std::swap(deck[size_t(i)], deck[j]);
      h[size_t(i)] = deck[size_t(i)];
    }
  }
  return out;
}

// 6-max deals of 17 distinct cards: seat k's hole cards at 2k, 2k + 1 (k < 6), the board at 12..16.
std::vector<std::array<gs::Card, 17>> make_deals(size_t n, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<std::array<gs::Card, 17>> out(n);
  std::array<gs::Card, 52> deck{};
  for (int i = 0; i < 52; ++i) deck[size_t(i)] = gs::Card(i);
  for (auto& d : out) {
    for (int i = 0; i < 17; ++i) {
      const size_t j = size_t(i) + size_t(rng() % uint64_t(52 - i));
      std::swap(deck[size_t(i)], deck[j]);
      d[size_t(i)] = deck[size_t(i)];
    }
  }
  return out;
}

template <class F>
double ns_per_op(size_t ops, F&& f) {
  const auto t0 = Clock::now();
  f();
  return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / double(ops);
}

volatile uint64_t g_sink = 0;

}  // namespace

int main(int argc, char** argv) {
  const double millions = argc > 1 ? std::atof(argv[1]) : 20.0;
  const size_t ops = size_t(millions * 1e6);
  const size_t pool = 1 << 20;  // distinct inputs, reused cyclically (fits L2/L3 like a traversal's deal)
  const auto hands = make_hands(pool, 1);
  const size_t mask = pool - 1;
  std::printf("poker_core_bench: %zu operations per row, %zu distinct random hands, 1 thread\n", ops, pool);

  // ---- 7-card ranks ----
  {
    const double t = ns_per_op(ops, [&] {
      uint64_t s = 0;
      for (size_t i = 0; i < ops; ++i) s += gs::evaluate_hand(std::span<const gs::Card>(hands[i & mask]));
      g_sink = g_sink + s;
    });
    std::printf("%-58s %8.2f ns\n", "gs::evaluate_hand(7 cards)", t);
  }
  {
    static const omp::HandEvaluator eval;
    const double t = ns_per_op(ops, [&] {
      uint64_t s = 0;
      for (size_t i = 0; i < ops; ++i) {
        const auto& h = hands[i & mask];
        omp::Hand x = omp::Hand::empty();
        for (gs::Card c : h) x += omp::Hand(unsigned(c));
        s += eval.evaluate(x);
      }
      g_sink = g_sink + s;
    });
    std::printf("%-58s %8.2f ns\n", "OMPEval inline, 7 cards from scratch", t);
  }
  // One board, six seats (a 6-max showdown): BoardEval vs OMPEval inline board + 2 (the HU engine's path).
  // Pre-dealt 6-max deals (6 disjoint hole pairs and a board from one deck), so every counted rank is
  // evaluated (MC2 review: the first version skipped pairs colliding with the board but counted them).
  {
    const size_t dpool = 1 << 18;
    const auto deals6 = make_deals(dpool, 2);
    const size_t dmask = dpool - 1;
    {
      const size_t deals = ops / 6;
      const double t = ns_per_op(deals * 6, [&] {
        uint64_t s = 0;
        for (size_t d = 0; d < deals; ++d) {
          const auto& h = deals6[d & dmask];
          const gs::BoardEval be(std::span<const gs::Card>(h.data() + 12, 5));
          for (int k = 0; k < 6; ++k) s += be.rank(h[size_t(2 * k)], h[size_t(2 * k + 1)]);
        }
        g_sink = g_sink + s;
      });
      std::printf("%-58s %8.2f ns\n", "gs::BoardEval: board once, rank per seat (6 seats)", t);
    }
    {
      static const omp::HandEvaluator eval;
      const size_t deals = ops / 6;
      const double t = ns_per_op(deals * 6, [&] {
        uint64_t s = 0;
        for (size_t d = 0; d < deals; ++d) {
          const auto& h = deals6[d & dmask];
          omp::Hand board = omp::Hand::empty();
          for (int k = 12; k < 17; ++k) board += omp::Hand(unsigned(h[size_t(k)]));
          for (int k = 0; k < 6; ++k)
            s += eval.evaluate(board + omp::Hand(unsigned(h[size_t(2 * k)])) +
                               omp::Hand(unsigned(h[size_t(2 * k + 1)])));
        }
        g_sink = g_sink + s;
      });
      std::printf("%-58s %8.2f ns\n", "OMPEval inline: board once, rank per seat (HU engine path)", t);
    }
  }

  // ---- Waugh indices ----
  for (int board = 0; board <= 5; ++board) {
    if (board == 1 || board == 2) continue;
    const gs::RoundIndexer& ix = gs::hand_indexer(board);
    const size_t n = 2 + size_t(board);
    // Hands as [hole0, hole1, board...]: the first n cards of each entry with the board taken from index 2.
    const double t = ns_per_op(ops, [&] {
      uint64_t s = 0;
      for (size_t i = 0; i < ops; ++i) s += ix.index(std::span<const gs::Card>(hands[i & mask].data(), n));
      g_sink = g_sink + s;
    });
    char label[96];
    std::snprintf(label, sizeof label, "RoundIndexer::index [2%s] (%llu classes)",
                  board == 0   ? ""
                  : board == 3 ? ",3"
                  : board == 4 ? ",4"
                               : ",5",
                  (unsigned long long)ix.total_classes());
    std::printf("%-58s %8.2f ns\n", label, t);
  }

  // ---- Pot settlement ----
  for (int seats : {2, 6, 10}) {
    std::mt19937_64 rng{uint64_t(seats)};
    const size_t ninputs = 4096;
    std::vector<gs::PotInput> inputs(ninputs);
    std::vector<std::array<gs::HandRank, gs::kMaxSeats>> ranks(ninputs);
    for (size_t i = 0; i < ninputs; ++i) {
      gs::PotInput& in = inputs[i];
      in.num_seats = seats;
      const gs::Chips level = 100 + gs::Chips(rng() % 9900);
      for (int s = 0; s < seats; ++s) {
        const bool folded = s > 1 && rng() % 2;
        if (folded) in.folded |= gs::SeatMask{1} << s;
        in.committed[size_t(s)] = folded ? gs::Chips(rng() % uint64_t(level))
                                         : (rng() % 3 ? level : 1 + gs::Chips(rng() % uint64_t(level)));
        ranks[i][size_t(s)] = gs::HandRank(4096 + rng() % 30000);
      }
      in.saw_flop = true;
    }
    gs::RakeRule rk;
    rk.rate = 0.05;
    rk.cap = 300;
    const double t = ns_per_op(ops / 10, [&] {
      double s = 0;
      for (size_t i = 0; i < ops / 10; ++i) {
        const size_t k = i & (ninputs - 1);
        s += gs::settle_pots(inputs[k], ranks[k], rk).net[0];
      }
      g_sink = g_sink + uint64_t(s);
    });
    char label[96];
    std::snprintf(label, sizeof label, "gs::settle_pots, %d seats, side pots + rake", seats);
    std::printf("%-58s %8.2f ns\n", label, t);
  }

  // ---- A whole 6-max deal: shuffle 17 cards, 6 river ranks, 6 x (flop, turn, river) indices ----
  {
    const size_t deals = ops / 20;
    std::mt19937_64 rng(3);
    std::array<gs::Card, 52> deck{};
    for (int i = 0; i < 52; ++i) deck[size_t(i)] = gs::Card(i);
    const gs::RoundIndexer& fx = gs::flop_hand_indexer();
    const gs::RoundIndexer& tx = gs::turn_hand_indexer();
    const gs::RoundIndexer& rx = gs::river_hand_indexer();
    const double t = ns_per_op(deals, [&] {
      uint64_t s = 0;
      for (size_t d = 0; d < deals; ++d) {
        for (int i = 0; i < 17; ++i) {
          const size_t j = size_t(i) + size_t(rng() % uint64_t(52 - i));
          std::swap(deck[size_t(i)], deck[j]);
        }
        const gs::BoardEval be(std::span<const gs::Card>(deck.data() + 12, 5));
        std::array<gs::Card, 7> h{};
        for (int k = 0; k < 5; ++k) h[size_t(2 + k)] = deck[size_t(12 + k)];
        for (int seat = 0; seat < 6; ++seat) {
          h[0] = deck[size_t(2 * seat)];
          h[1] = deck[size_t(2 * seat + 1)];
          s += be.rank(h[0], h[1]);
          s += fx.index(std::span<const gs::Card>(h.data(), 5));
          s += tx.index(std::span<const gs::Card>(h.data(), 6));
          s += rx.index(std::span<const gs::Card>(h.data(), 7));
        }
      }
      g_sink = g_sink + s;
    });
    std::printf("%-58s %8.2f ns\n", "6-max deal: shuffle, 6 ranks, 18 hand indices", t);
  }
  std::printf("(checksum %llu)\n", (unsigned long long)g_sink);
  return 0;
}
