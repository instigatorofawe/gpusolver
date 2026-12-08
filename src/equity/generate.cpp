// Board-major generators of the exact equity tables (docs/design/mc2t.md §3, preflop_scope.md §4.2).
#include "gpusolver/equity/generate.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::equity {

namespace {

constexpr uint16_t kDeadRank = 0xFFFF;  // above every real rank: a dead combo never counts as beaten

// Static lookups shared by both generators.
struct Lookups {
  std::array<std::array<int16_t, kNumCards>, kNumCards> combo{};  // combo index of {x, y}, -1 on the diagonal
  // Slot of partner y in the classes of combos holding x: rank(y) * 2 + (suit(y) == suit(x)); 26 slots.
  std::array<std::array<uint8_t, kNumCards>, kNumCards> slot{};
  std::array<std::array<int16_t, 26>, kNumCards> slot_class{};   // class of a slot for card x (-1: none)
  std::array<std::array<int16_t, 24>, kNumCombos> perm_combo{};  // combo under each of the 24 suit perms
  std::array<std::vector<int16_t>, kClasses> class_combos;       // combos of each class, ascending

  Lookups() {
    for (int x = 0; x < kNumCards; ++x) {
      slot_class[size_t(x)].fill(-1);
      for (int y = 0; y < kNumCards; ++y) {
        combo[size_t(x)][size_t(y)] = x == y ? int16_t(-1) : int16_t(combo_index(Card(x), Card(y)));
        if (x == y) continue;
        const int s = rank_of(Card(y)) * 2 + (suit_of(Card(y)) == suit_of(Card(x)) ? 1 : 0);
        slot[size_t(x)][size_t(y)] = uint8_t(s);
        slot_class[size_t(x)][size_t(s)] = kComboClass[size_t(combo_index(Card(x), Card(y)))];
      }
    }
    std::array<uint8_t, 4> p{0, 1, 2, 3};
    int k = 0;
    do {
      for (int c = 0; c < kNumCombos; ++c)
        perm_combo[size_t(c)][size_t(k)] = int16_t(combo_index(permute_suit(combo_hole(c), p)));
      ++k;
    } while (std::next_permutation(p.begin(), p.end()));
    for (int c = 0; c < kNumCombos; ++c) class_combos[size_t(kComboClass[size_t(c)])].push_back(int16_t(c));
  }
};

const Lookups& lookups() {
  static const Lookups t;
  return t;
}

struct BoardRanks {
  std::array<uint16_t, kNumCombos> rank;  // kDeadRank for combos touching the board
  std::array<int16_t, kNumCombos> live;   // live combo indices, first `num_live`
  int num_live = 0;
  std::array<uint8_t, kNumCards> live_cards;
  int num_live_cards = 0;
  CardMask board_mask = 0;

  void set(std::span<const Card> board) {
    const BoardEval ev(board);
    const CardMask bm = ev.board_mask();
    board_mask = bm;
    num_live = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      const Hole h = combo_hole(c);
      if (h.mask() & bm) {
        rank[size_t(c)] = kDeadRank;
      } else {
        rank[size_t(c)] = ev.rank(h);
        live[size_t(num_live++)] = int16_t(c);
      }
    }
    num_live_cards = 0;
    for (int x = 0; x < kNumCards; ++x)
      if (!((bm >> x) & 1)) live_cards[size_t(num_live_cards++)] = uint8_t(x);
  }
};

std::unique_ptr<ThreadPool> own_pool(ThreadPool*& pool) {
  std::unique_ptr<ThreadPool> own;
  if (!pool) {
    own = std::make_unique<ThreadPool>(ThreadPoolOptions{});
    pool = own.get();
  }
  return own;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void note(std::vector<std::string>& out, size_t max_report, const std::string& s) {
  if (out.size() < max_report) out.push_back(s);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Heads-up sweep
// ---------------------------------------------------------------------------------------------------------

HuTables generate_hu(ThreadPool* pool, const ProgressFn& progress) {
  const auto t0 = std::chrono::steady_clock::now();
  const auto own = own_pool(pool);
  const Lookups& lk = lookups();
  const RoundIndexer& ix = river_unordered_indexer();
  const uint64_t nboards = ix.total_classes();
  const int nt = pool->num_threads();

  // U[x][y] = sum over canonical boards B of orbit(B) x (2 [r_x > r_y] + [r_x = r_y]), x, y live on B.
  std::vector<std::vector<uint32_t>> acc(static_cast<size_t>(nt));
  std::vector<uint64_t> weight(static_cast<size_t>(nt), 0);
  std::atomic<uint64_t> done{0};
  std::mutex progress_mu;
  pool->parallel_for(0, nboards, 16, [&](size_t b0, size_t b1, int worker) {
    std::vector<uint32_t>& U = acc[size_t(worker)];
    if (U.empty()) U.assign(size_t(kNumCombos) * kNumCombos, 0);
    BoardRanks br;
    for (size_t b = b0; b < b1; ++b) {
      const CanonicalResult cr = ix.unindex(b);
      const uint32_t w = cr.multiplicity;
      weight[size_t(worker)] += w;
      br.set(cr.canonical);
      const uint16_t* r = br.rank.data();
      for (int k = 0; k < br.num_live; ++k) {
        const int x = br.live[size_t(k)];
        const uint16_t rx = r[x];
        uint32_t* row = &U[size_t(x) * kNumCombos];
        // Every combo y at once; dead ones rank kDeadRank and score 0. Pairs sharing a card with x get junk
        // that is never read (the symmetrization below reads disjoint pairs only).
        for (int y = 0; y < kNumCombos; ++y) row[y] += w * (uint32_t(rx > r[y]) + uint32_t(rx >= r[y]));
      }
    }
    const uint64_t d = done.fetch_add(b1 - b0) + (b1 - b0);
    if (progress) {
      std::lock_guard<std::mutex> g(progress_mu);
      progress(d, nboards);
    }
  });

  const double board_seconds = seconds_since(t0);
  // Reduce (in parallel over rows), then symmetrize: T(x, y) = (1/24) sum over suit permutations s of
  // U(s x, s y), also in parallel over rows x.
  std::vector<uint32_t> U(size_t(kNumCombos) * kNumCombos, 0);
  uint64_t total_weight = 0;
  for (int t = 0; t < nt; ++t) total_weight += weight[size_t(t)];
  pool->parallel_for(0, size_t(kNumCombos), 16, [&](size_t x0, size_t x1, int) {
    for (int t = 0; t < nt; ++t) {
      if (acc[size_t(t)].empty()) continue;
      const uint32_t* src = acc[size_t(t)].data();
      for (size_t i = x0 * kNumCombos; i < x1 * kNumCombos; ++i) U[i] += src[i];
    }
  });
  acc.clear();
  HuTables out;
  out.stats.boards = nboards;
  out.stats.board_weight = total_weight;
  out.stats.threads = nt;
  out.stats.board_seconds = board_seconds;
  if (total_weight != kRiverBoards)
    out.stats.failures.push_back("board weights sum to " + std::to_string(total_weight));

  std::vector<uint32_t> T(size_t(kNumCombos) * kNumCombos, 0);
  std::atomic<uint64_t> not_divisible{0};
  pool->parallel_for(0, size_t(kNumCombos), 8, [&](size_t x0, size_t x1, int) {
    for (size_t x = x0; x < x1; ++x)
      for (int y = 0; y < kNumCombos; ++y) {
        if (int(x) == y || (combo_mask(int(x)) & combo_mask(y))) continue;
        uint64_t sum = 0;
        for (int k = 0; k < 24; ++k)
          sum += U[size_t(lk.perm_combo[x][size_t(k)]) * kNumCombos +
                   size_t(lk.perm_combo[size_t(y)][size_t(k)])];
        if (sum % 24 != 0) not_divisible.fetch_add(1);
        T[x * kNumCombos + size_t(y)] = uint32_t(sum / 24);
      }
  });
  if (not_divisible.load() != 0)
    out.stats.failures.push_back("suit symmetrization not divisible by 24 at " +
                                 std::to_string(not_divisible.load()) + " pairs");
  out.combo.half_points.assign(kComboPairs, 0);
  std::vector<uint64_t> hp_class(size_t(kClasses) * kClasses, 0);
  for (int x = 0; x < kNumCombos; ++x)
    for (int y = 0; y < kNumCombos; ++y) {
      if (x == y || (combo_mask(x) & combo_mask(y))) continue;
      const uint32_t v = T[size_t(x) * kNumCombos + size_t(y)];
      if (x < y) out.combo.half_points[combo_pair_index(x, y)] = v;
      hp_class[size_t(kComboClass[size_t(x)]) * kClasses + size_t(kComboClass[size_t(y)])] += v;
    }
  const std::vector<uint32_t> deals = hu_class_deals();
  out.cls.deals.assign(kClassPairs, 0);
  out.cls.half_points.assign(kClassPairs, 0);
  for (int i = 0; i < kClasses; ++i)
    for (int j = i; j < kClasses; ++j) {
      out.cls.deals[pair_index(i, j)] = deals[size_t(i) * kClasses + size_t(j)];
      out.cls.half_points[pair_index(i, j)] = uint32_t(hp_class[size_t(i) * kClasses + size_t(j)]);
    }
  const std::vector<std::string> f = check_hu_tables(out.cls, out.combo);
  out.stats.failures.insert(out.stats.failures.end(), f.begin(), f.end());
  out.stats.seconds = seconds_since(t0);
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// Three-way kernel
// ---------------------------------------------------------------------------------------------------------

ThreewayAccumulator::ThreewayAccumulator()
    : s12_(size_t(kClasses) * kS12Slab, 0.0),
      h2_(size_t(kClasses) * kH2Slab, 0.0),
      s12f_(size_t(kClasses) * kS12Slab, 0.0f),
      h2f_(size_t(kClasses) * kH2Slab, 0.0f) {}

void ThreewayAccumulator::clear() {
  std::fill(s12_.begin(), s12_.end(), 0.0);
  std::fill(h2_.begin(), h2_.end(), 0.0);
  std::fill(s12f_.begin(), s12f_.end(), 0.0f);
  std::fill(h2f_.begin(), h2f_.end(), 0.0f);
  pending_weight_ = 0;
}

void ThreewayAccumulator::flush() {
  for (size_t i = 0; i < s12_.size(); ++i) s12_[i] += double(s12f_[i]);
  for (size_t i = 0; i < h2_.size(); ++i) h2_[i] += double(h2f_[i]);
  std::fill(s12f_.begin(), s12f_.end(), 0.0f);
  std::fill(h2f_.begin(), h2f_.end(), 0.0f);
  pending_weight_ = 0;
}

double ThreewayAccumulator::s12(int a, int b, int c) const {
  const size_t k = size_t(a) * kS12Slab + (b <= c ? pair_index(b, c) : pair_index(c, b));
  return s12_[k] + double(s12f_[k]);
}
double ThreewayAccumulator::h2(int a, int b, int c) const {
  if (b < a) throw std::invalid_argument("ThreewayAccumulator::h2: rows b < a are not accumulated");
  const size_t k = size_t(a) * kH2Slab + size_t(b) * kClasses + size_t(c);
  return h2_[k] + double(h2f_[k]);
}

void ThreewayAccumulator::merge(const ThreewayAccumulator& o) {
  for (size_t i = 0; i < s12_.size(); ++i) s12_[i] += o.s12_[i] + double(o.s12f_[i]);
  for (size_t i = 0; i < h2_.size(); ++i) h2_[i] += o.h2_[i] + double(o.h2f_[i]);
}

namespace {

// Per-board state of the three-way kernel: ranks, rank levels and the class counts below / at each level.
struct ThreewayBoard {
  BoardRanks br;
  std::array<uint16_t, kNumCombos> level{};  // rank level of each live combo (0 = lowest)
  std::vector<int16_t> less;                 // [level * 169 + b]: live class-b combos ranked below the level
  std::vector<int16_t> eq;                   // [level * 169 + b]: live class-b combos at the level
  std::array<int32_t, kClasses> count{};     // live class-b combos

  void set(std::span<const Card> board) {
    br.set(board);
    std::array<int16_t, kNumCombos> order;
    std::copy_n(br.live.begin(), br.num_live, order.begin());
    const uint16_t* r = br.rank.data();
    std::sort(order.begin(), order.begin() + br.num_live, [r](int16_t a, int16_t b) { return r[a] < r[b]; });
    int levels = 0;
    for (int k = 0; k < br.num_live; ++k)
      if (k == 0 || r[order[size_t(k)]] != r[order[size_t(k - 1)]]) ++levels;
    less.assign(size_t(levels) * kClasses, 0);
    eq.assign(size_t(levels) * kClasses, 0);
    std::array<int16_t, kClasses> run{};
    int lv = -1;
    for (int k = 0; k < br.num_live; ++k) {
      const int c = order[size_t(k)];
      if (k == 0 || r[c] != r[order[size_t(k - 1)]]) {
        if (lv >= 0) {
          for (int b = 0; b < kClasses; ++b) run[size_t(b)] += eq[size_t(lv) * kClasses + size_t(b)];
        }
        ++lv;
        std::copy(run.begin(), run.end(), less.begin() + ptrdiff_t(size_t(lv) * kClasses));
      }
      level[size_t(c)] = uint16_t(lv);
      ++eq[size_t(lv) * kClasses + size_t(kComboClass[size_t(c)])];
    }
    count.fill(0);
    for (int k = 0; k < br.num_live; ++k) ++count[size_t(kComboClass[size_t(br.live[size_t(k)])])];
  }
};

}  // namespace

void ThreewayAccumulator::add_board(std::span<const Card> board, double w) {
  if (board.size() != 5) throw std::invalid_argument("ThreewayAccumulator::add_board: 5 cards");
  if (!(w >= 1.0 && w <= double(kMaxPendingWeight)) || w != std::floor(w))
    throw std::invalid_argument("ThreewayAccumulator::add_board: weight must be an integer in [1, " +
                                std::to_string(kMaxPendingWeight) + "]");
  if (pending_weight_ + uint32_t(w) > kMaxPendingWeight) flush();
  pending_weight_ += uint32_t(w);
  const Lookups& lk = lookups();
  thread_local ThreewayBoard tb;
  tb.set(board);
  const BoardRanks& br = tb.br;
  const uint16_t* rank = br.rank.data();

  // Working sums in f32: every value here is an integer below 2^24 until the next flush (kMaxPendingWeight,
  // mc2t.md §3.3), so f32 arithmetic is exact and twice as wide as f64.
  const float wf = float(w);
  alignas(64) std::array<float, kClasses> G, E, N;
  std::array<int32_t, kClasses> L, Q, Nc;
  std::array<int16_t, kClasses> enz;  // classes with E != 0
  // Per class: the overlap corrections of all its combos, by rank of the shared card. int16 is exact: a slot
  // holds at most 3 partners (g <= 6, e <= 3), so an entry is at most 12 combos x 4 cards x (3 x 6 x 6 + 3 x
  // 3) = 5,616 (ms) or 12 x 4 x 6 x 3 = 864 (mh).
  alignas(64) static thread_local int16_t ms[13][26][26], mh[13][26][26];
  std::array<uint32_t, 13> used;  // bit s of used[rho]: slot s has combos
  for (int a = 0; a < kClasses; ++a) {
    float* S = &s12f_[size_t(a) * kS12Slab];
    float* H = &h2f_[size_t(a) * kH2Slab];
    std::memset(ms, 0, sizeof ms);
    std::memset(mh, 0, sizeof mh);
    used.fill(0);
    for (int16_t i : lk.class_combos[size_t(a)]) {
      const uint16_t r = rank[i];
      if (r == kDeadRank) continue;
      const Hole hi = combo_hole(i);
      const int u = hi.c1, v = hi.c2;
      const size_t lv = tb.level[size_t(i)];
      for (int b = 0; b < kClasses; ++b) {
        L[size_t(b)] = tb.less[lv * kClasses + size_t(b)];
        Q[size_t(b)] = tb.eq[lv * kClasses + size_t(b)];
        Nc[size_t(b)] = tb.count[size_t(b)];
      }
      // Remove the combos sharing a card with i (i itself once: it is at level lv).
      auto remove = [&](int beta) {
        const uint16_t rb = rank[beta];
        if (rb == kDeadRank) return;
        const size_t cb = size_t(kComboClass[size_t(beta)]);
        if (rb < r)
          --L[cb];
        else if (rb == r)
          --Q[cb];
        --Nc[cb];
      };
      for (int z = 0; z < kNumCards; ++z) {
        if (z != u) remove(lk.combo[size_t(u)][size_t(z)]);
        if (z != u && z != v) remove(lk.combo[size_t(v)][size_t(z)]);
      }
      int ne = 0;
      for (int b = 0; b < kClasses; ++b) {
        G[size_t(b)] = float(2 * L[size_t(b)] + Q[size_t(b)]);
        E[size_t(b)] = float(Q[size_t(b)]);
        N[size_t(b)] = float(Nc[size_t(b)]);
        if (Q[size_t(b)] != 0) enz[size_t(ne++)] = int16_t(b);
      }

      // Dense terms: S += w (3 G (x) G + E (x) E) on b <= c; H += w G (x) N on rows b >= a (E2 needs i < j
      // only). Diagonal add-back of beta = gamma: S[b][b] += w (3 sum g'^2 + sum e^2) = w (12 L + 4 Q);
      // H[b][b] += w G.
      for (int b = 0; b < kClasses; ++b) {
        const float gb = G[size_t(b)];
        if (gb == 0.0f) continue;
        float* srow = S + pair_index(b, b) - size_t(b);  // srow[c] for c >= b
        const float g3 = 3.0f * wf * gb;
        for (int c = b; c < kClasses; ++c) srow[c] += g3 * G[size_t(c)];
        if (b < a) continue;
        float* hrow = H + size_t(b) * kClasses;
        const float gw = wf * gb;
        for (int c = 0; c < kClasses; ++c) hrow[c] += gw * N[size_t(c)];
        hrow[b] += gw;
      }
      for (int p = 0; p < ne; ++p) {
        const int b = enz[size_t(p)];
        float* srow = S + pair_index(b, b) - size_t(b);
        const float eb = wf * E[size_t(b)];
        for (int q = p; q < ne; ++q) srow[enz[size_t(q)]] += eb * E[size_t(enz[size_t(q)])];
      }
      for (int b = 0; b < kClasses; ++b) {
        if (L[size_t(b)] == 0 && Q[size_t(b)] == 0) continue;
        S[pair_index(b, b)] += wf * float(12 * L[size_t(b)] + 4 * Q[size_t(b)]);
      }

      // Overlap correction: pairs (beta, gamma) sharing a card x (x not in i, both disjoint from i). The
      // combos holding x fall into 26 slots (partner rank x 2 + suited), and a slot's class depends on x's
      // rank only, so every x of one rank, for every combo i of the class, accumulates into one small local
      // matrix per rank, scattered into the class slabs once per class and board (below).
      for (int rho = 0; rho < 13; ++rho) {
        for (int suit = 0; suit < 4; ++suit) {
          const int x = int(make_card(rho, suit));
          if (x == u || x == v || ((br.board_mask >> x) & 1)) continue;  // in i or on the board
          alignas(64) int16_t gx[26] = {}, ex[26] = {}, nx[26] = {};
          for (int ky = 0; ky < br.num_live_cards; ++ky) {
            const int y = br.live_cards[size_t(ky)];
            if (y == x || y == u || y == v) continue;
            const uint16_t rb = rank[lk.combo[size_t(x)][size_t(y)]];
            const int sl = lk.slot[size_t(x)][size_t(y)];
            gx[sl] = int16_t(gx[sl] + (rb < r ? 2 : rb == r ? 1 : 0));
            ex[sl] = int16_t(ex[sl] + (rb == r ? 1 : 0));
            ++nx[sl];
            used[rho] |= 1u << sl;
          }
          for (int p = 0; p < 26; ++p) {
            const int16_t g3 = int16_t(3 * gx[p]), e1 = ex[p], g1 = gx[p];
            for (int q = 0; q < 26; ++q) {
              ms[rho][p][q] = int16_t(ms[rho][p][q] + g3 * gx[q] + e1 * ex[q]);
              mh[rho][p][q] = int16_t(mh[rho][p][q] + g1 * nx[q]);
            }
          }
        }
      }
    }
    // Scatter the class's overlap corrections.
    for (int rho = 0; rho < 13; ++rho) {
      if (!used[rho]) continue;
      std::array<int8_t, 26> slots;
      int ns = 0;
      for (uint32_t m = used[rho]; m; m &= m - 1) slots[size_t(ns++)] = int8_t(__builtin_ctz(m));
      const auto& sc = lk.slot_class[size_t(make_card(rho, 0))];
      for (int p = 0; p < ns; ++p) {
        const int sp = slots[size_t(p)];
        const int b = sc[size_t(sp)];
        float* hrow = H + size_t(b) * kClasses;
        for (int q = 0; q < ns; ++q) {
          const int sq = slots[size_t(q)];
          const int c = sc[size_t(sq)];
          if (b >= a) hrow[c] -= wf * float(mh[rho][sp][sq]);
          if (b <= c) S[pair_index(b, c)] -= wf * float(ms[rho][sp][sq]);
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// Three-way generator
// ---------------------------------------------------------------------------------------------------------

ThreewaySums accumulate_threeway(ThreadPool* pool, const ProgressFn& progress, uint64_t board_limit) {
  const auto t0 = std::chrono::steady_clock::now();
  const auto own = own_pool(pool);
  const RoundIndexer& ix = river_unordered_indexer();
  uint64_t nboards = ix.total_classes();
  if (board_limit > 0 && board_limit < nboards) nboards = board_limit;
  const int nt = pool->num_threads();

  std::vector<std::unique_ptr<ThreewayAccumulator>> acc(static_cast<size_t>(nt));
  std::vector<uint64_t> weight(static_cast<size_t>(nt), 0);
  std::atomic<uint64_t> done{0};
  std::mutex progress_mu;
  pool->parallel_for(0, nboards, 4, [&](size_t b0, size_t b1, int worker) {
    auto& A = acc[size_t(worker)];
    if (!A) A = std::make_unique<ThreewayAccumulator>();
    for (size_t b = b0; b < b1; ++b) {
      const CanonicalResult cr = ix.unindex(b);
      weight[size_t(worker)] += cr.multiplicity;
      A->add_board(cr.canonical, double(cr.multiplicity));
    }
    const uint64_t d = done.fetch_add(b1 - b0) + (b1 - b0);
    if (progress) {
      std::lock_guard<std::mutex> g(progress_mu);
      progress(d, nboards);
    }
  });
  ThreewaySums out;
  out.stats.board_seconds = seconds_since(t0);
  out.stats.boards = nboards;
  out.stats.threads = nt;
  // Reduce into the first accumulator (exact integer sums: order does not matter).
  for (int t = 0; t < nt; ++t) {
    out.stats.board_weight += weight[size_t(t)];
    if (!acc[size_t(t)]) continue;
    if (!out.acc)
      out.acc = std::move(acc[size_t(t)]);
    else {
      out.acc->merge(*acc[size_t(t)]);
      acc[size_t(t)].reset();
    }
  }
  if (!out.acc) out.acc = std::make_unique<ThreewayAccumulator>();
  return out;
}

ThreewayTables generate_threeway(ThreadPool* pool, const ProgressFn& progress, uint64_t board_limit) {
  const auto t0 = std::chrono::steady_clock::now();
  ThreewaySums sums = accumulate_threeway(pool, progress, board_limit);
  const ThreewayAccumulator* total = sums.acc.get();

  ThreewayTables out;
  out.stats = sums.stats;
  std::vector<std::string>& fail = out.stats.failures;
  if (board_limit == 0 && out.stats.board_weight != kRiverBoards)
    note(fail, 20, "board weights sum to " + std::to_string(out.stats.board_weight));

  const std::vector<uint32_t> n3 = threeway_class_deals_dense();
  auto deals = [&](int a, int b, int c) {
    return uint64_t(n3[(size_t(a) * kClasses + size_t(b)) * kClasses + size_t(c)]);
  };
  out.shares.deals.assign(kClassTriples, 0);
  out.shares.shares.assign(kClassTriples, {0.0, 0.0, 0.0});
  for (uint32_t idx = 0; idx < kClassTriples; ++idx) {
    const std::array<int, 3> t = colex_triple(idx);
    const uint64_t n = deals(t[0], t[1], t[2]);
    out.shares.deals[idx] = uint16_t(n);
    const double s[3] = {total->s12(t[0], t[1], t[2]), total->s12(t[1], t[0], t[2]),
                         total->s12(t[2], t[0], t[1])};
    const double den = 12.0 * double(n) * double(kBoardsThreeway);
    if (s[0] + s[1] + s[2] != den)  // exact: integers below 2^53
      note(fail, 20,
           "three-way shares of slot " + std::to_string(idx) + " sum to " +
               std::to_string(s[0] + s[1] + s[2]) + ", expected " + std::to_string(den));
    if (n == 0) continue;
    for (int p = 0; p < 3; ++p) out.shares.shares[idx][size_t(p)] = s[p] / den;
  }
  out.dead.e2.assign(size_t(kDeadClassEntries), 0.0);
  for (int i = 0; i < kClasses; ++i)
    for (int j = i; j < kClasses; ++j)
      for (int k = 0; k < kClasses; ++k) {
        const uint64_t n = deals(i, j, k);
        const double den = 2.0 * double(n) * double(kBoardsThreeway);
        const double hij = total->h2(i, j, k);
        if (i == j && 2.0 * hij != den)
          note(fail, 20,
               "E2 points of (" + std::to_string(i) + ", " + std::to_string(i) + " | " + std::to_string(k) +
                   ") are not half of the deals: " + std::to_string(hij));
        if (n == 0 && hij != 0) note(fail, 20, "impossible E2 entry has points");
        if (i == j || n == 0) continue;
        out.dead.e2[size_t(pair_index_strict(i, j)) * kClasses + size_t(k)] = hij / den;
      }
  out.stats.seconds = seconds_since(t0);
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// Checks on finished tables
// ---------------------------------------------------------------------------------------------------------

std::vector<std::string> check_hu_tables(const HuClassTable& cls, const HuComboTable& combo,
                                         size_t max_report) {
  std::vector<std::string> f;
  if (cls.deals.size() != kClassPairs || cls.half_points.size() != kClassPairs ||
      combo.half_points.size() != kComboPairs)
    return {"wrong table sizes"};
  // Deal counts: the combinatorial count, every ordered deal once.
  const std::vector<uint32_t> d = hu_class_deals();
  uint64_t sum = 0;
  for (int i = 0; i < kClasses; ++i)
    for (int j = 0; j < kClasses; ++j) {
      sum += d[size_t(i) * kClasses + size_t(j)];
      if (cls.deals_of(i, j) != d[size_t(i) * kClasses + size_t(j)])
        note(f, max_report, "deals differ at " + std::to_string(i) + "," + std::to_string(j));
    }
  if (sum != kHuOrderedDeals) note(f, max_report, "deal counts sum to " + std::to_string(sum));
  // Combo pairs: overlapping pairs 0, disjoint pairs within [0, 2 C(48,5)]; class sums = class table.
  std::vector<uint64_t> hp(size_t(kClasses) * kClasses, 0);
  uint64_t disjoint = 0;
  for (int x = 0; x < kNumCombos; ++x)
    for (int y = x + 1; y < kNumCombos; ++y) {
      const uint32_t v = combo.half_points[combo_pair_index(x, y)];
      if (combo_mask(x) & combo_mask(y)) {
        if (v != 0) note(f, max_report, "overlapping combo pair not 0");
        continue;
      }
      ++disjoint;
      if (v > 2 * kBoardsHu) note(f, max_report, "combo half-points out of range");
      const int a = kComboClass[size_t(x)], b = kComboClass[size_t(y)];
      hp[size_t(a) * kClasses + size_t(b)] += v;
      hp[size_t(b) * kClasses + size_t(a)] += 2 * kBoardsHu - v;
    }
  if (disjoint != kDisjointComboPairs)
    note(f, max_report, "disjoint combo pairs: " + std::to_string(disjoint));
  for (int i = 0; i < kClasses; ++i)
    for (int j = i; j < kClasses; ++j) {
      const uint32_t p = pair_index(i, j);
      const uint64_t want = hp[size_t(i) * kClasses + size_t(j)];
      if (cls.half_points[p] != want)
        note(f, max_report,
             "class half-points != sum of combo half-points at " + hand_class_name(i) + " vs " +
                 hand_class_name(j));
      if (i == j && uint64_t(cls.half_points[p]) != uint64_t(cls.deals[p]) * kBoardsHu)
        note(f, max_report, "diagonal not 0.5 at " + hand_class_name(i));
    }
  return f;
}

std::vector<std::string> check_threeway_tables(const ThreewayTable& t, const DeadClassTable& d,
                                               const HuClassTable& hu, size_t max_report,
                                               double* lote_max_dev) {
  std::vector<std::string> f;
  if (t.deals.size() != kClassTriples || t.shares.size() != kClassTriples || d.e2.size() != kDeadClassEntries)
    return {"wrong table sizes"};
  const std::vector<uint32_t> n3 = threeway_class_deals_dense();
  auto deals = [&](int a, int b, int c) {
    return uint64_t(n3[(size_t(a) * kClasses + size_t(b)) * kClasses + size_t(c)]);
  };
  // Deals, and the integer share numerators recovered from the f64 shares (exact: 12 n C(46,5) < 2^35, so
  // the stored quotient carries the numerator to within 1e-6).
  uint64_t ordered = 0;
  for (uint32_t idx = 0; idx < kClassTriples; ++idx) {
    const std::array<int, 3> c = colex_triple(idx);
    const uint64_t n = deals(c[0], c[1], c[2]);
    ordered += n * num_orderings(c);
    if (t.deals[idx] != n) note(f, max_report, "three-way deals differ at slot " + std::to_string(idx));
    if ((n > 0) != class_triple_possible(c[0], c[1], c[2]))
      note(f, max_report, "possible() wrong at slot " + std::to_string(idx));
    if (n == 0) {
      if (t.shares[idx][0] != 0 || t.shares[idx][1] != 0 || t.shares[idx][2] != 0)
        note(f, max_report, "impossible slot not 0");
      continue;
    }
    const double den = 12.0 * double(n) * double(kBoardsThreeway);
    int64_t sum = 0;
    for (int p = 0; p < 3; ++p) {
      const double num = t.shares[idx][size_t(p)] * den;
      const double rn = std::nearbyint(num);
      if (std::fabs(num - rn) > 1e-3)
        note(f, max_report, "share numerator not an integer at slot " + std::to_string(idx));
      sum += int64_t(rn);
      if (p > 0 && c[size_t(p)] == c[size_t(p - 1)] &&
          t.shares[idx][size_t(p)] != t.shares[idx][size_t(p - 1)])
        note(f, max_report, "equal classes with different shares at slot " + std::to_string(idx));
    }
    if (sum != int64_t(den)) note(f, max_report, "shares do not sum to 1 at slot " + std::to_string(idx));
  }
  if (ordered != kThreewayOrderedDeals)
    note(f, max_report, "three-way ordered deals: " + std::to_string(ordered));
  // E2: the law of total expectation against the heads-up table, exactly in integers
  //   sum_k 2 n(i,j,k) C(46,5) E2[i,j|k] = C(43,2) x half_points_HU(i,j),   sum_k n(i,j,k) = C(48,2) n(i,j),
  // and in f64: sum_k n E2 / sum_k n = E_HU(i, j) within 1e-12.
  double worst = 0;
  for (int i = 0; i < kClasses; ++i)
    for (int j = i + 1; j < kClasses; ++j) {
      int64_t num = 0;
      uint64_t nsum = 0;
      double wsum = 0;
      for (int k = 0; k < kClasses; ++k) {
        const uint64_t n = deals(i, j, k);
        const double e = d.e2[size_t(pair_index_strict(i, j)) * kClasses + size_t(k)];
        if (n == 0) {
          if (e != 0) note(f, max_report, "impossible E2 entry not 0");
          continue;
        }
        const double x = e * 2.0 * double(n) * double(kBoardsThreeway);
        num += int64_t(std::nearbyint(x));
        nsum += n;
        wsum += double(n) * e;
      }
      const uint32_t p = pair_index(i, j);
      if (nsum != 1128 * uint64_t(hu.deals[p]))
        note(f, max_report, "sum_k deals(i,j,k) != 1128 deals(i,j) at " + std::to_string(p));
      if (num != int64_t(903) * int64_t(hu.half_points[p]))
        note(f, max_report,
             "E2 total expectation (integers) fails at " + hand_class_name(i) + " vs " + hand_class_name(j));
      worst = std::max(worst, std::fabs(wsum / double(nsum) - hu.equity(i, j)));
    }
  if (lote_max_dev) *lote_max_dev = worst;
  if (worst > 1e-12) note(f, max_report, "E2 total expectation (f64) off by " + std::to_string(worst));
  return f;
}

}  // namespace gs::equity
