// All-in equity, exact and Monte Carlo (plo_equity.hpp; docs/design/pl2.md §5).
#include "gpusolver/plo_equity.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <exception>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/omaha_eval.hpp"

namespace gs {

namespace {

constexpr int kMaxPlayers = 10;

uint64_t lcm_upto(int n) {
  uint64_t l = 1;
  for (int i = 2; i <= n; ++i) l = std::lcm(l, uint64_t(i));
  return l;
}

HandRank showdown_rank(bool omaha, const HoleCards& h, const std::array<Card, 5>& board) {
  if (omaha) return evaluate_omaha(h.cards(), std::span<const Card>(board));
  std::array<Card, kMaxHandCards + 5> all{};
  for (int i = 0; i < h.k; ++i) all[size_t(i)] = h.c[size_t(i)];
  for (int i = 0; i < 5; ++i) all[size_t(h.k + i)] = board[size_t(i)];
  return evaluate_hand(std::span<const Card>(all.data(), size_t(h.k + 5)));
}

// Runs f(chunk) for chunk = 0..n-1 on `threads` threads (work taken in order from a shared counter); rethrows the
// first exception after every thread has finished.
template <class F>
void run_chunks(uint64_t n, int threads, F&& f) {
  const int t = int(std::max<uint64_t>(1, std::min<uint64_t>(uint64_t(std::max(threads, 1)), n)));
  std::atomic<uint64_t> next{0};
  std::exception_ptr err;
  std::mutex mu;
  const auto work = [&] {
    for (;;) {
      const uint64_t c = next.fetch_add(1);
      if (c >= n) return;
      try {
        f(c);
      } catch (...) {
        std::lock_guard<std::mutex> lock(mu);
        if (!err) err = std::current_exception();
        next = n;  // stop handing out work
        return;
      }
    }
  };
  if (t == 1) {
    work();
  } else {
    std::vector<std::thread> pool;
    for (int i = 0; i < t; ++i) pool.emplace_back(work);
    for (auto& th : pool) th.join();
  }
  if (err) std::rethrow_exception(err);
}

// Validates the variant's hand size and that no card is used twice; returns the mask of every card used.
CardMask check_cards(int k, std::span<const HoleCards> hands, std::span<const Card> board, const char* what) {
  CardMask used = 0;
  for (Card c : board) {
    if (c >= kNumCards || has_card(used, c)) throw std::invalid_argument(std::string(what) + ": bad or repeated board card");
    used |= card_bit(c);
  }
  for (const HoleCards& h : hands) {
    if (h.k != k)
      throw std::invalid_argument(std::string(what) + ": a hand has " + std::to_string(h.k) + " cards, the variant " +
                                  std::to_string(k));
    if (h.mask() & used) throw std::invalid_argument(std::string(what) + ": " + hole_cards_string(h) + " shares a card");
    used |= h.mask();
  }
  return used;
}

// splitmix64: a small, fast, well-mixed generator; one per Monte Carlo chunk.
struct Rng {
  uint64_t s;
  uint64_t next() {
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  uint32_t below(uint32_t n) { return uint32_t((uint64_t(uint32_t(next() >> 32)) * n) >> 32); }  // [0, n)
  double unit() { return double(next() >> 11) * 0x1.0p-53; }                                      // [0, 1)
};

// Vose's alias table over a range's weights.
struct Alias {
  std::vector<double> prob;
  std::vector<uint32_t> alias;
  explicit Alias(const std::vector<double>& w) {
    const size_t n = w.size();
    prob.assign(n, 0);
    alias.assign(n, 0);
    const double total = std::accumulate(w.begin(), w.end(), 0.0);
    std::vector<double> scaled(n);
    std::vector<uint32_t> small, large;
    for (size_t i = 0; i < n; ++i) {
      scaled[i] = w[i] * double(n) / total;
      (scaled[i] < 1 ? small : large).push_back(uint32_t(i));
    }
    while (!small.empty() && !large.empty()) {
      const uint32_t s = small.back(), l = large.back();
      small.pop_back();
      prob[s] = scaled[s];
      alias[s] = l;
      scaled[l] = scaled[l] + scaled[s] - 1;
      if (scaled[l] < 1) {
        large.pop_back();
        small.push_back(l);
      }
    }
    for (uint32_t i : large) prob[i] = 1;
    for (uint32_t i : small) prob[i] = 1;  // rounding leftovers
  }
  uint32_t sample(Rng& r) const {
    const uint32_t i = r.below(uint32_t(prob.size()));
    return r.unit() < prob[i] ? i : alias[i];
  }
};

}  // namespace

uint64_t runout_count(int dead_cards, int board_cards) {
  const int m = kNumCards - dead_cards, r = 5 - board_cards;
  if (m < 0 || r < 0 || r > m) return 0;
  uint64_t c = 1;
  for (int i = 1; i <= r; ++i) c = c * uint64_t(m - r + i) / uint64_t(i);
  return c;
}

ExactEquity exact_equity(Variant v, std::span<const HoleCards> hands, std::span<const Card> board, int threads) {
  const int n = int(hands.size());
  if (n < 2 || n > kMaxPlayers) throw std::invalid_argument("exact_equity: 2 to 10 hands");
  if (board.size() > 5) throw std::invalid_argument("exact_equity: at most 5 board cards");
  const bool omaha = variant_info(v).exactly_two;
  const CardMask used = check_cards(hole_cards(v), hands, board, "exact_equity");
  std::vector<Card> rem;
  for (int c = 0; c < kNumCards; ++c)
    if (!has_card(used, Card(c))) rem.push_back(Card(c));
  const int m = int(rem.size()), r = 5 - int(board.size());
  if (r > m) throw std::invalid_argument("exact_equity: not enough cards left for the board");
  const uint64_t L = lcm_upto(n);

  struct Acc {
    uint64_t boards = 0;
    std::array<uint64_t, kMaxPlayers> share{}, wins{}, ties{};
  };
  // Chunk = the first runout card's position (all runouts when r == 0).
  const uint64_t chunks = r == 0 ? 1 : uint64_t(m - r + 1);
  std::vector<Acc> acc(chunks);
  run_chunks(chunks, threads, [&](uint64_t chunk) {
    Acc& a = acc[chunk];
    std::array<Card, 5> b{};
    for (size_t i = 0; i < board.size(); ++i) b[i] = board[i];
    const size_t fixed = board.size();
    std::array<HandRank, kMaxPlayers> rk{};
    const auto showdown = [&] {
      HandRank best = 0;
      for (int i = 0; i < n; ++i) {
        rk[size_t(i)] = showdown_rank(omaha, hands[size_t(i)], b);
        best = std::max(best, rk[size_t(i)]);
      }
      int k = 0;
      for (int i = 0; i < n; ++i) k += rk[size_t(i)] == best;
      for (int i = 0; i < n; ++i)
        if (rk[size_t(i)] == best) {
          a.share[size_t(i)] += L / uint64_t(k);
          (k == 1 ? a.wins : a.ties)[size_t(i)] += 1;
        }
      ++a.boards;
    };
    if (r == 0) {
      showdown();
      return;
    }
    b[fixed] = rem[chunk];
    // The other r - 1 cards: combinations of positions chunk+1 .. m-1, in lexicographic order.
    const int q = r - 1;
    std::array<int, 5> pos{};
    for (int i = 0; i < q; ++i) pos[size_t(i)] = int(chunk) + 1 + i;
    if (q > 0 && pos[size_t(q - 1)] >= m) return;
    for (;;) {
      for (int i = 0; i < q; ++i) b[fixed + 1 + size_t(i)] = rem[size_t(pos[size_t(i)])];
      showdown();
      int i = q - 1;
      while (i >= 0 && pos[size_t(i)] == m - q + i) --i;
      if (i < 0) break;
      ++pos[size_t(i)];
      for (int j = i + 1; j < q; ++j) pos[size_t(j)] = pos[size_t(j - 1)] + 1;
    }
  });

  ExactEquity out;
  out.share.assign(size_t(n), 0);
  out.wins.assign(size_t(n), 0);
  out.ties.assign(size_t(n), 0);
  for (const Acc& a : acc) {
    out.boards += a.boards;
    for (int i = 0; i < n; ++i) {
      out.share[size_t(i)] += a.share[size_t(i)];
      out.wins[size_t(i)] += a.wins[size_t(i)];
      out.ties[size_t(i)] += a.ties[size_t(i)];
    }
  }
  out.denominator = out.boards * L;
  return out;
}

McEquity mc_equity(Variant v, std::span<const WeightedHands> players, std::span<const Card> board, uint64_t samples,
                   uint64_t seed, int threads) {
  const int n = int(players.size());
  if (n < 2 || n > kMaxPlayers) throw std::invalid_argument("mc_equity: 2 to 10 players");
  if (board.size() > 5) throw std::invalid_argument("mc_equity: at most 5 board cards");
  if (samples == 0) throw std::invalid_argument("mc_equity: samples must be positive");
  const int k = hole_cards(v);
  const bool omaha = variant_info(v).exactly_two;
  const CardMask board_mask = check_cards(k, {}, board, "mc_equity");
  if (int(board.size()) + n * k > kNumCards) throw std::invalid_argument("mc_equity: too many players for one deck");

  // Each range without the hands that touch the board, with its alias table.
  std::vector<std::vector<HoleCards>> hands(players.size());
  std::vector<std::vector<CardMask>> masks(players.size());
  std::vector<Alias> alias;
  std::array<bool, kMaxPlayers> random{};
  for (int p = 0; p < n; ++p) {
    const WeightedHands& w = players[size_t(p)];
    if (w.hands.size() != w.weights.size()) throw std::invalid_argument("mc_equity: hands and weights differ in size");
    if (w.hands.empty()) {  // a random hand: K cards dealt uniformly from what the others leave
      random[size_t(p)] = true;
      alias.emplace_back(std::vector<double>{1.0});
      continue;
    }
    std::vector<double> kept;
    for (size_t i = 0; i < w.hands.size(); ++i) {
      const HoleCards& h = w.hands[i];
      if (h.k != k) throw std::invalid_argument("mc_equity: a hand has the wrong number of cards");
      if (!(w.weights[i] > 0) || (h.mask() & board_mask)) continue;
      hands[size_t(p)].push_back(h);
      masks[size_t(p)].push_back(h.mask());
      kept.push_back(w.weights[i]);
    }
    if (kept.empty())
      throw std::invalid_argument("mc_equity: player " + std::to_string(p + 1) + " has no hand that avoids the board");
    alias.emplace_back(kept);
  }

  constexpr uint64_t kChunk = uint64_t(1) << 16;
  const uint64_t chunks = (samples + kChunk - 1) / kChunk;
  struct Acc {
    uint64_t samples = 0, attempts = 0;
    std::array<double, kMaxPlayers> sum{}, sumsq{};
  };
  std::vector<Acc> acc(chunks);
  const size_t fixed = board.size();
  run_chunks(chunks, threads, [&](uint64_t chunk) {
    Acc& a = acc[chunk];
    const uint64_t want = std::min(kChunk, samples - chunk * kChunk);
    const uint64_t cap = 1000 * want + 100000;
    Rng rng{seed ^ (0xD1B54A32D192ED03ull * (chunk + 1))};
    std::array<Card, 5> b{};
    for (size_t i = 0; i < fixed; ++i) b[i] = board[i];
    std::array<uint32_t, kMaxPlayers> pick{};
    std::array<HandRank, kMaxPlayers> rk{};
    std::array<HoleCards, kMaxPlayers> dealt{};
    while (a.samples < want) {
      if (a.attempts >= cap)
        throw std::runtime_error("the ranges cannot be dealt together without sharing cards (accepted " +
                                 std::to_string(a.samples) + " of " + std::to_string(a.attempts) + " deals)");
      ++a.attempts;
      CardMask used = board_mask;
      bool ok = true;
      for (int p = 0; p < n && ok; ++p) {
        if (random[size_t(p)]) continue;
        pick[size_t(p)] = alias[size_t(p)].sample(rng);
        const CardMask hm = masks[size_t(p)][pick[size_t(p)]];
        ok = !(hm & used);
        used |= hm;
      }
      if (!ok) continue;
      // Random hands after the ranged ones: uniform over the cards left (the same joint law as rejection).
      for (int p = 0; p < n; ++p) {
        if (!random[size_t(p)]) continue;
        HoleCards& h = dealt[size_t(p)];
        h.k = uint8_t(k);
        for (int i = 0; i < k; ++i) {
          Card c;
          do c = Card(rng.below(kNumCards));
          while (has_card(used, c));
          used |= card_bit(c);
          h.c[size_t(i)] = c;  // unsorted: showdown_rank takes the cards in any order
        }
      }
      for (size_t i = fixed; i < 5; ++i) {
        Card c;
        do c = Card(rng.below(kNumCards));
        while (has_card(used, c));
        used |= card_bit(c);
        b[i] = c;
      }
      HandRank best = 0;
      for (int p = 0; p < n; ++p) {
        const HoleCards& h = random[size_t(p)] ? dealt[size_t(p)] : hands[size_t(p)][pick[size_t(p)]];
        rk[size_t(p)] = showdown_rank(omaha, h, b);
        best = std::max(best, rk[size_t(p)]);
      }
      int tied = 0;
      for (int p = 0; p < n; ++p) tied += rk[size_t(p)] == best;
      for (int p = 0; p < n; ++p)
        if (rk[size_t(p)] == best) {
          const double s = 1.0 / tied;
          a.sum[size_t(p)] += s;
          a.sumsq[size_t(p)] += s * s;
        }
      ++a.samples;
    }
  });

  McEquity out;
  std::array<double, kMaxPlayers> sum{}, sumsq{};
  for (const Acc& a : acc) {
    out.samples += a.samples;
    out.attempts += a.attempts;
    for (int p = 0; p < n; ++p) {
      sum[size_t(p)] += a.sum[size_t(p)];
      sumsq[size_t(p)] += a.sumsq[size_t(p)];
    }
  }
  const double ns = double(out.samples);
  for (int p = 0; p < n; ++p) {
    const double mean = sum[size_t(p)] / ns;
    const double var = std::max(0.0, sumsq[size_t(p)] / ns - mean * mean);
    out.equity.push_back(mean);
    out.se.push_back(std::sqrt(var / ns));
  }
  return out;
}

}  // namespace gs
