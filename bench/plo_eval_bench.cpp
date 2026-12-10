// plo_eval_bench (docs/design/pl1.md §5, §6): the Omaha evaluator's throughput and the long PV0 checks.
//
//   plo_eval_bench [--boards N] [--seed S]
//       Throughput, one thread: the pair table's build per board, and ns per hand for the three methods of
//       plo_scope.md §3.2 (A from scratch, B pair table over a hand list in random order, C rank_all in
//       nested colex order) for PLO4 / PLO5 / PLO6 on random river boards; hold'em 7-card ranks for scale.
//   plo_eval_bench --check [--boards 1000] [--pairs 100000000] [--threads 6] [--seed 1]
//       PV0 (plo_scope.md §6): every PLO4 hand on each of N random river boards through rank_all, the
//       from-scratch path and the independent oracle (tests/omaha_oracle.hpp); then M random (hand, river)
//       deals, from scratch against the oracle (and the pair table on one deal in 64). Exit 1 on a mismatch.
//   plo_eval_bench --distinct [--threads 6]
//       Distinct pair-table ranks over all 2,598,960 river boards (max, where, mean; plo_scope.md §3.2).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "omaha_oracle.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using gs::Card;
using gs::CardMask;
using gs::HandRank;

double secs(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

volatile uint64_t g_sink = 0;

std::vector<Card> deal(std::mt19937_64& rng, int n, CardMask& used) {
  std::vector<Card> out;
  while (int(out.size()) < n) {
    const Card c = Card(rng() % 52);
    if ((used >> c) & 1) continue;
    used |= CardMask{1} << c;
    out.push_back(c);
  }
  return out;
}

struct Args {
  bool check = false, distinct = false;
  int boards = -1;
  uint64_t pairs = 100000000;
  int threads = 6;
  uint64_t seed = 1;
};

// ---------------------------------------------------------------------------------------------------------
// Throughput
// ---------------------------------------------------------------------------------------------------------
int run_throughput(const Args& a) {
  const int nboards = a.boards > 0 ? a.boards : 64;
  std::mt19937_64 rng(a.seed);
  std::vector<std::vector<Card>> boards;
  for (int i = 0; i < nboards; ++i) {
    CardMask used = 0;
    boards.push_back(deal(rng, 5, used));
  }
  std::printf("plo_eval_bench: %d random river boards, seed %llu, 1 thread\n", nboards,
              (unsigned long long)a.seed);

  // Pair-table build.
  {
    const int reps = 20;
    const auto t0 = Clock::now();
    uint64_t s = 0;
    for (int r = 0; r < reps; ++r)
      for (const auto& b : boards) s += gs::OmahaBoardEval(b).pair_rank(Card(50), Card(51));
    g_sink = g_sink + s;
    std::printf("%-62s %10.2f us\n", "pair table build per river board (1,081 pairs x 10 triples)",
                secs(t0) * 1e6 / double(reps * nboards));
  }

  for (int k : {4, 5, 6}) {
    const gs::HandSpace space(k);
    // A: from scratch, random (hand, board) deals.
    {
      const size_t n = k == 4 ? 2000000 : k == 5 ? 1000000 : 400000;
      std::vector<std::array<Card, 11>> deals(1 << 14);
      for (auto& d : deals) {
        CardMask used = 0;
        const auto c = deal(rng, k + 5, used);
        std::copy(c.begin(), c.end(), d.begin());
      }
      const auto t0 = Clock::now();
      uint64_t s = 0;
      for (size_t i = 0; i < n; ++i) {
        const auto& d = deals[i & (deals.size() - 1)];
        s += gs::evaluate_omaha(std::span<const Card>(d.data(), size_t(k)), std::span<const Card>(d.data() + k, 5));
      }
      g_sink = g_sink + s;
      char label[96];
      std::snprintf(label, sizeof label, "PLO%d A: evaluate_omaha from scratch (%d five-card ranks)", k,
                    int(gs::binom52(k, 2)) * 10);
      std::printf("%-62s %10.2f ns/hand\n", label, secs(t0) * 1e9 / double(n));
    }
    // B: pair table over the board's live hands in random order (PLO4 all 178,365; PLO5/6 a 200,000 sample).
    // C: rank_all over the whole space (every slot written; ns per live hand and per slot).
    {
      const int nb = std::min(nboards, k == 6 ? 8 : 32);
      double tb = 0, tbuild = 0, tc = 0;
      uint64_t hands_b = 0, live_c = 0, slots_c = 0;
      std::vector<HandRank> out(space.size());
      for (int bi = 0; bi < nb; ++bi) {
        const auto& b = boards[size_t(bi)];
        const CardMask bm = [&] {
          CardMask m = 0;
          for (Card c : b) m |= CardMask{1} << c;
          return m;
        }();
        std::vector<gs::HoleCards> list;
        if (k == 4) {
          list.reserve(space.live_count(bm));
          space.for_each_live(bm, [&](gs::HandIndex, const gs::HoleCards& h) { list.push_back(h); });
        } else {
          std::uniform_int_distribution<uint32_t> pick(0, space.size() - 1);
          while (list.size() < 200000) {
            const gs::HoleCards h = space.hand(pick(rng));
            if (!(h.mask() & bm)) list.push_back(h);
          }
        }
        std::shuffle(list.begin(), list.end(), rng);
        const auto t0 = Clock::now();
        const gs::OmahaBoardEval be(b);
        tbuild += secs(t0);
        const auto t1 = Clock::now();
        be.rank_list(list, out);
        tb += secs(t1);
        hands_b += list.size();
        g_sink = g_sink + out[0];
        const auto t2 = Clock::now();
        be.rank_all(space, out);
        tc += secs(t2);
        live_c += space.live_count(bm);
        slots_c += space.size();
        g_sink = g_sink + out[space.size() - 1];
      }
      char label[96];
      std::snprintf(label, sizeof label, "PLO%d B: pair table, hand list in random order (%d lookups)", k,
                    int(gs::binom52(k, 2)));
      std::printf("%-62s %10.2f ns/hand (+%.3f ns/hand table build)\n", label, tb * 1e9 / double(hands_b),
                  tbuild * 1e9 / double(hands_b));
      std::snprintf(label, sizeof label, "PLO%d C: rank_all, nested colex order", k);
      std::printf("%-62s %10.2f ns/live hand (%.2f ns/slot; %.2f ms per board)\n", label,
                  tc * 1e9 / double(live_c), tc * 1e9 / double(slots_c), tc * 1e3 / double(nb));
    }
  }
  // Hold'em, for scale: 7-card ranks of every live hole pair on a river (BoardEval::rank_all).
  {
    std::vector<gs::Hole> holes;
    std::vector<HandRank> out(gs::kNumCombos);
    double t = 0;
    uint64_t n = 0;
    const int reps = 50;
    for (const auto& b : boards) {
      const gs::BoardEval be(b);
      holes.clear();
      for (int c = 0; c < gs::kNumCombos; ++c)
        if (!(gs::combo_mask(c) & be.board_mask())) holes.push_back(gs::combo_hole(c));
      const auto t0 = Clock::now();
      for (int r = 0; r < reps; ++r) be.rank_all(holes, out);
      t += secs(t0);
      n += uint64_t(reps) * holes.size();
      g_sink = g_sink + out[0];
    }
    std::printf("%-62s %10.2f ns/hand\n", "NLHE 7-card BoardEval::rank_all (1,081 hole pairs)", t * 1e9 / double(n));
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------------------
// PV0 check
// ---------------------------------------------------------------------------------------------------------
int run_check(const Args& a) {
  const int nboards = a.boards >= 0 ? a.boards : 1000;
  const auto t0 = Clock::now();
  const gs::test::RankTranslator tr;
  if (!tr.ok() || tr.classes() != 7462) {
    std::printf("FAIL: the oracle's five-card order differs from OMPEval's\n");
    return 1;
  }
  std::printf("oracle five-card order = OMPEval's on all 2,598,960 hands (7,462 classes), %.1fs\n", secs(t0));
  const gs::HandSpace space(4);
  std::atomic<uint64_t> hands{0}, bad{0};
  std::atomic<int> next{0};
  const auto t1 = Clock::now();
  auto board_worker = [&] {
    std::vector<HandRank> all(space.size());
    for (int b; (b = next.fetch_add(1)) < nboards;) {
      std::mt19937_64 rng(a.seed * 1000003ull + uint64_t(b));  // board b is the same at any thread count
      CardMask used = 0;
      const auto board = deal(rng, 5, used);
      const gs::OmahaBoardEval be(board);
      be.rank_all(space, all);
      uint64_t n = 0, x = 0;
      space.for_each_live(used, [&](gs::HandIndex i, const gs::HoleCards& h) {
        ++n;
        const HandRank naive = gs::evaluate_omaha(h.cards(), board);
        const HandRank oracle = tr.rank(gs::test::oracle_omaha_key(h.cards(), board));
        if (all[i] != naive || naive != oracle || be.rank(h) != naive || naive == gs::kNoHandRank) {
          if (x++ < 3)
            std::printf("MISMATCH board %d hand %s: rank_all %u naive %u oracle %u\n", b,
                        gs::hole_cards_string(h).c_str(), unsigned(all[i]), unsigned(naive), unsigned(oracle));
        }
      });
      hands += n;
      bad += x;
    }
  };
  std::vector<std::thread> pool;
  for (int t = 0; t < a.threads; ++t) pool.emplace_back(board_worker);
  for (auto& th : pool) th.join();
  std::printf("boards: %d random rivers, %llu PLO4 hands (all live hands per board), %llu mismatches, %.1fs\n",
              nboards, (unsigned long long)hands.load(), (unsigned long long)bad.load(), secs(t1));

  // Random deals.
  const auto t2 = Clock::now();
  std::atomic<uint64_t> deals_bad{0};
  pool.clear();
  const uint64_t per = (a.pairs + uint64_t(a.threads) - 1) / uint64_t(a.threads);
  for (int t = 0; t < a.threads; ++t)
    pool.emplace_back([&, t] {
      std::mt19937_64 rng(a.seed * 7919ull + uint64_t(t) + 17);
      const uint64_t lo = per * uint64_t(t), hi = std::min(a.pairs, lo + per);
      uint64_t x = 0;
      for (uint64_t d = lo; d < hi; ++d) {
        CardMask used = 0;
        const auto hole = deal(rng, 4, used);
        const auto board = deal(rng, 5, used);
        const HandRank naive = gs::evaluate_omaha(hole, board);
        bool ok = naive == tr.rank(gs::test::oracle_omaha_key(hole, board));
        if ((d & 63) == 0) ok = ok && gs::OmahaBoardEval(board).rank(hole) == naive;
        if (!ok && x++ < 3) std::printf("MISMATCH deal %llu\n", (unsigned long long)d);
      }
      deals_bad += x;
    });
  for (auto& th : pool) th.join();
  std::printf("deals: %llu random (PLO4 hand, river), %llu mismatches, %.1fs\n", (unsigned long long)a.pairs,
              (unsigned long long)deals_bad.load(), secs(t2));
  const bool ok = bad.load() == 0 && deals_bad.load() == 0;
  std::printf("%s (threads %d, seed %llu, total %.1fs)\n", ok ? "PASS" : "FAIL", a.threads,
              (unsigned long long)a.seed, secs(t0));
  return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------------------
// Distinct pair-table ranks over every river
// ---------------------------------------------------------------------------------------------------------
int run_distinct(const Args& a) {
  const auto t0 = Clock::now();
  // Boards by colex index over 5-card sets; threads take blocks.
  const uint32_t total = gs::binom52(52, 5);
  std::atomic<uint32_t> next{0};
  struct Result {
    int max = 0;
    uint64_t at_max = 0, sum = 0, boards = 0;
    uint32_t first_max = 0;
  };
  std::vector<Result> res(size_t(a.threads));
  std::vector<std::thread> pool;
  for (int t = 0; t < a.threads; ++t)
    pool.emplace_back([&, t] {
      Result& r = res[size_t(t)];
      std::vector<uint64_t> seen(65536 / 64);
      for (;;) {
        const uint32_t lo = next.fetch_add(4096);
        if (lo >= total) break;
        const uint32_t hi = std::min(total, lo + 4096);
        for (uint32_t i = lo; i < hi; ++i) {
          const gs::HoleCards b = gs::colex_hand(i, 5);
          const gs::OmahaBoardEval be(b.cards());
          std::fill(seen.begin(), seen.end(), 0);
          int n = 0;
          for (int x = 1; x < 52; ++x)
            for (int y = 0; y < x; ++y) {
              const HandRank v = be.pair_rank(Card(x), Card(y));
              if (v == gs::kNoHandRank) continue;
              uint64_t& w = seen[v >> 6];
              if (!((w >> (v & 63)) & 1)) {
                w |= uint64_t{1} << (v & 63);
                ++n;
              }
            }
          r.sum += uint64_t(n);
          ++r.boards;
          if (n > r.max) {
            r.max = n;
            r.at_max = 0;
            r.first_max = i;
          }
          if (n == r.max) ++r.at_max;
        }
      }
    });
  for (auto& th : pool) th.join();
  Result all;
  for (const Result& r : res) {
    all.sum += r.sum;
    all.boards += r.boards;
    if (r.max > all.max) {
      all.max = r.max;
      all.at_max = 0;
      all.first_max = r.first_max;
    }
    if (r.max == all.max) all.at_max += r.at_max;
  }
  std::printf("distinct pair-table ranks over %llu river boards: max %d on %llu boards (e.g. %s), mean %.4f; "
              "%.1fs, %d threads\n",
              (unsigned long long)all.boards, all.max, (unsigned long long)all.at_max,
              gs::hole_cards_string(gs::colex_hand(all.first_max, 5)).c_str(), double(all.sum) / double(all.boards),
              secs(t0), a.threads);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string s = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "plo_eval_bench: %s needs a value\n", s.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (s == "--check") a.check = true;
    else if (s == "--distinct") a.distinct = true;
    else if (s == "--boards") a.boards = std::atoi(next());
    else if (s == "--pairs") a.pairs = std::strtoull(next(), nullptr, 10);
    else if (s == "--threads") a.threads = std::max(1, std::atoi(next()));
    else if (s == "--seed") a.seed = std::strtoull(next(), nullptr, 10);
    else {
      std::fprintf(stderr,
                   "usage: plo_eval_bench [--check | --distinct] [--boards N] [--pairs M] [--threads T] [--seed S]\n");
      return 2;
    }
  }
  if (a.check) return run_check(a);
  if (a.distinct) return run_distinct(a);
  return run_throughput(a);
}
