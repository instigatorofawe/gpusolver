// UA4 (docs/design/ua4.md): showdown equity and joint weights in a pot of three (pot_equity3), against brute force:
// every pair of the other two seats' hands and every runout, ranked with the evaluator.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/node_equity.hpp"
#include "test_framework.hpp"

namespace {

using gs::Card;
using gs::CardMask;
using gs::kNumCombos;

struct Rng {
  uint64_t x = 0x2545F4914F6CDD1Dull;
  double operator()() {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return double(x >> 11) * (1.0 / 9007199254740992.0);
  }
};

// A sparse random range (about `n` combos off the board) so brute force stays small.
std::array<float, kNumCombos> sparse_range(Rng& rnd, CardMask board, int n) {
  std::array<float, kNumCombos> r{};
  for (int c = 0; c < kNumCombos; ++c)
    if (!(gs::combo_mask(c) & board) && rnd() < double(n) / 1200.0) r[size_t(c)] = float(0.1 + 0.9 * rnd());
  return r;
}

struct Brute {
  double share = 0, weight = 0;
};

// Hero combo h of seat s against seats a and b (b live or dead), every pair and runout.
Brute brute(const std::vector<Card>& board, const std::array<const float*, 3>& r, int s, int a, int b, bool b_live,
            int h) {
  Brute out;
  const CardMask bm = gs::mask_of(board);
  const CardMask hm = gs::combo_mask(h);
  std::vector<Card> deck;
  for (int c = 0; c < gs::kNumCards; ++c)
    if (!((bm >> c) & 1)) deck.push_back(Card(c));
  const int k = 5 - int(board.size());
  for (int x = 0; x < kNumCombos; ++x) {
    const double wa = r[size_t(a)][x];
    if (!(wa > 0) || (gs::combo_mask(x) & (bm | hm))) continue;
    for (int y = 0; y < kNumCombos; ++y) {
      const double wb = r[size_t(b)][y];
      if (!(wb > 0) || (gs::combo_mask(y) & (bm | hm | gs::combo_mask(x)))) continue;
      const CardMask used = bm | hm | gs::combo_mask(x) | gs::combo_mask(y);
      auto eval = [&](const std::array<Card, 5>& full) {
        const gs::BoardEval be(std::span<const Card>(full.data(), 5));
        const gs::HandRank rh = be.rank(gs::combo_hole(h)), ra = be.rank(gs::combo_hole(x)),
                           rb = be.rank(gs::combo_hole(y));
        gs::HandRank best = std::max(rh, ra);
        if (b_live) best = std::max(best, rb);
        if (rh < best) return 0.0;
        int tied = 1 + (ra == best ? 1 : 0) + (b_live && rb == best ? 1 : 0);
        return 1.0 / tied;
      };
      std::array<Card, 5> full{};
      std::copy(board.begin(), board.end(), full.begin());
      double sum = 0, n = 0;
      if (k == 0) {
        sum = eval(full);
        n = 1;
      } else if (k == 1) {
        for (Card t : deck) {
          if ((used >> t) & 1) continue;
          full[4] = t;
          sum += eval(full);
          n += 1;
        }
      } else {
        for (size_t i = 0; i < deck.size(); ++i)
          for (size_t j = i + 1; j < deck.size(); ++j) {
            if (((used >> deck[i]) & 1) || ((used >> deck[j]) & 1)) continue;
            full[3] = deck[i];
            full[4] = deck[j];
            sum += eval(full);
            n += 1;
          }
      }
      out.share += wa * wb * sum / n;
      out.weight += wa * wb;
    }
  }
  return out;
}

}  // namespace

TEST(ua4_pot_equity3_brute_force) {
  Rng rnd;
  gs::ThreadPoolOptions po;
  po.num_threads = 3;
  gs::ThreadPool pool(po);
  int checked = 0;
  for (const char* b : {"QsJh2h3c4d", "QsJh2h3c", "Ts9s8d", "AsKsQsJsTs"}) {
    const std::vector<Card> board = *gs::parse_cards(b);
    const CardMask bm = gs::mask_of(board);
    const bool flop = board.size() == 3;
    // Flops: fewer combos (brute force is per runout).
    const int n = flop ? 40 : 160;
    std::array<std::array<float, kNumCombos>, 3> rr = {sparse_range(rnd, bm, n), sparse_range(rnd, bm, n),
                                                     sparse_range(rnd, bm, n)};
    const std::array<const float*, 3> r = {rr[0].data(), rr[1].data(), rr[2].data()};
    const std::array<std::span<const float, kNumCombos>, 3> spans = {std::span<const float, kNumCombos>(rr[0]),
                                                                     std::span<const float, kNumCombos>(rr[1]),
                                                                     std::span<const float, kNumCombos>(rr[2])};
    for (const std::array<bool, 3> live : {std::array<bool, 3>{true, true, true}, std::array<bool, 3>{true, false, true}}) {
      const gs::mccfr_engine::PotEquity3 pe = gs::mccfr_engine::pot_equity3(board, spans, live, flop ? &pool : nullptr);
      CHECK(pe.equity[1].empty() == !live[1] && pe.matchups[1].empty() == !live[1]);
      for (int s = 0; s < 3; ++s) {
        if (!live[size_t(s)]) continue;
        int a = (s + 1) % 3, bb = (s + 2) % 3;
        if (!live[size_t(a)]) std::swap(a, bb);
        int tested = 0;
        for (int c = 0; c < kNumCombos && tested < (flop ? 3 : 12); ++c) {
          if (!(rr[size_t(s)][size_t(c)] > 0)) {
            CHECK(pe.equity[size_t(s)][size_t(c)] == 0.f && pe.matchups[size_t(s)][size_t(c)] == 0.f);
            continue;
          }
          const Brute br = brute(board, r, s, a, bb, live[size_t(bb)], c);
          CHECK_NEAR(pe.matchups[size_t(s)][size_t(c)], br.weight, 1e-3 * std::max(1.0, br.weight));
          if (br.weight > 0) CHECK_NEAR(pe.equity[size_t(s)][size_t(c)], br.share / br.weight, 2e-5);
          ++tested;
          ++checked;
        }
      }
    }
    // A royal flush on the board: three live hands always split three ways, two live (one dead) two ways.
    if (std::string(b) == "AsKsQsJsTs") {
      const auto pe = gs::mccfr_engine::pot_equity3(board, spans, {true, true, true});
      const auto pe2 = gs::mccfr_engine::pot_equity3(board, spans, {false, true, true});
      for (int c = 0; c < kNumCombos; ++c) {
        if (pe.matchups[0][size_t(c)] > 0) CHECK_NEAR(pe.equity[0][size_t(c)], 1.0 / 3.0, 1e-6);
        if (pe2.matchups[1][size_t(c)] > 0) CHECK_NEAR(pe2.equity[1][size_t(c)], 0.5, 1e-6);
      }
    }
  }
  std::printf("  pot_equity3: %d combos against brute force\n", checked);
  CHECK(checked > 100);
  // The pool and the calling thread give the same numbers (each runout is summed once, in any order).
  const std::vector<Card> turn = *gs::parse_cards("QsJh2h3c");
  std::array<std::array<float, kNumCombos>, 3> rr = {sparse_range(rnd, gs::mask_of(turn), 300),
                                                   sparse_range(rnd, gs::mask_of(turn), 300),
                                                   sparse_range(rnd, gs::mask_of(turn), 300)};
  const std::array<std::span<const float, kNumCombos>, 3> spans = {std::span<const float, kNumCombos>(rr[0]),
                                                                   std::span<const float, kNumCombos>(rr[1]),
                                                                   std::span<const float, kNumCombos>(rr[2])};
  const auto one = gs::mccfr_engine::pot_equity3(turn, spans, {true, true, true});
  const auto many = gs::mccfr_engine::pot_equity3(turn, spans, {true, true, true}, &pool);
  for (int c = 0; c < kNumCombos; ++c) CHECK_NEAR(one.equity[2][size_t(c)], many.equity[2][size_t(c)], 1e-6);
  // Fewer than two live seats, or a bad board, are refused.
  bool threw = false;
  try {
    gs::mccfr_engine::pot_equity3(turn, spans, {true, false, false});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    gs::mccfr_engine::pot_equity3(*gs::parse_cards("QsQs2h"), spans, {true, true, true});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// The deferred measurement of ua4.md §6: pot_equity3 at a flop node with full-width ranges (every combo off the
// board), single thread and pools of 4 and 12. Runs only with GS_UA4_TIMING=1 (timing belongs under the box's
// measurement lock, not in the suite).
TEST(ua4_pot_equity3_timing) {
  if (const char* e = std::getenv("GS_UA4_TIMING"); !e || std::string(e) != "1") return;
  const std::vector<Card> flop = *gs::parse_cards("QsJh2h");
  const CardMask bm = gs::mask_of(flop);
  std::array<std::array<float, kNumCombos>, 3> rr{};
  for (auto& r : rr)
    for (int c = 0; c < kNumCombos; ++c) r[size_t(c)] = (gs::combo_mask(c) & bm) ? 0.f : 1.f;
  const std::array<std::span<const float, kNumCombos>, 3> spans = {std::span<const float, kNumCombos>(rr[0]),
                                                                   std::span<const float, kNumCombos>(rr[1]),
                                                                   std::span<const float, kNumCombos>(rr[2])};
  for (const int threads : {1, 4, 12}) {
    std::unique_ptr<gs::ThreadPool> pool;
    if (threads > 1) {
      gs::ThreadPoolOptions po;
      po.num_threads = threads;
      pool = std::make_unique<gs::ThreadPool>(po);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto pe = gs::mccfr_engine::pot_equity3(flop, spans, {true, true, true}, pool.get());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  pot_equity3 flop, full ranges, %2d thread(s): %.1f ms\n", threads, ms);
    CHECK(pe.equity[0].size() == size_t(kNumCombos));
  }
}
