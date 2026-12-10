// Exact evaluation of a heads-up blueprint over a restricted flop set (MC11c step 1): see hu_flops_eval.hpp.
#include "mccfr_engine/hu_flops_eval.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int H = kNumCombos;  // 1,326 hands per board
constexpr int KC = 169;
constexpr int kTurns = 49;     // cards left after a flop
constexpr int kRivers = 48;    // cards left after a flop and a turn
constexpr int kValid5 = 1081;  // hands that miss a five-card board: C(47, 2)

// Time per kind of work, printed after each evaluate() when GS_FLOPS_EVAL_PROFILE is set (where the minutes go).
enum ProfKind { kPFold, kPShowdown, kPAllin, kPOppScale, kPOppSum, kPOwn, kPMix, kPCombinePr, kPCombineIr, kPExpand,
                kPCollapse, kPRecord, kPNum };
const char* const kProfName[kPNum] = {"fold",     "showdown",   "allin",      "opp_scale", "opp_sum",  "own_reach",
                                      "value_mix", "combine_pr", "combine_ir", "expand",    "collapse", "record"};
std::array<std::atomic<uint64_t>, kPNum> g_prof{};
const bool g_prof_on = std::getenv("GS_FLOPS_EVAL_PROFILE") != nullptr;
struct ProfScope {
  ProfKind k;
  std::chrono::steady_clock::time_point t0;
  explicit ProfScope(ProfKind kind) : k(kind) {
    if (g_prof_on) t0 = std::chrono::steady_clock::now();
  }
  ~ProfScope() {
    if (g_prof_on)
      g_prof[size_t(k)] += uint64_t(
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  }
};

template <class F>
void par(ThreadPool* pool, size_t n, size_t grain, F&& f) {
  if (n == 0) return;
  if (!pool || pool->num_threads() <= 1 || n <= grain) {
    f(size_t(0), n);
    return;
  }
  pool->parallel_for(size_t(0), n, grain, [&](size_t b, size_t e, int) { f(b, e); });
}

inline int c1_of(int h) { return combo_hole(h).c1; }
inline int c2_of(int h) { return combo_hole(h).c2; }

// Value / reach buffers by level, reused (a river vector is 25 MB per flop: allocating and faulting it in per node
// would cost more than the arithmetic).
class BufPool {
 public:
  explicit BufPool(std::array<size_t, 3> n) : n_(n) {}
  ~BufPool() = default;
  using Buf = std::shared_ptr<double[]>;
  Buf get(int level) {
    double* p = nullptr;
    auto& fl = free_[size_t(level)];
    if (!fl.empty()) {
      p = fl.back().release();
      fl.pop_back();
    } else {
      p = new double[n_[size_t(level)]];
    }
    live_ += n_[size_t(level)] * sizeof(double);
    peak_ = std::max(peak_, live_);
    return Buf(p, [this, level](double* q) {
      live_ -= n_[size_t(level)] * sizeof(double);
      free_[size_t(level)].emplace_back(q);
    });
  }
  uint64_t peak() const { return peak_; }

 private:
  std::array<size_t, 3> n_;
  std::array<std::vector<std::unique_ptr<double[]>>, 3> free_;
  uint64_t live_ = 0, peak_ = 0;
};
using Buf = BufPool::Buf;

// Infoset groups over the elements of one level: perm lists the member elements group by group.
struct Groups {
  std::vector<uint32_t> perm;
  std::vector<uint32_t> start;  // groups + 1
  size_t size() const { return start.empty() ? 0 : start.size() - 1; }
};

// Groups by a small dense key (counting sort); elements with key >= nkeys are left out.
template <class KeyFn>
Groups dense_groups(size_t n, uint32_t nkeys, KeyFn&& key) {
  Groups g;
  g.start.assign(size_t(nkeys) + 1, 0);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t k = key(i);
    if (k < nkeys) ++g.start[size_t(k) + 1];
  }
  for (size_t k = 0; k < nkeys; ++k) g.start[k + 1] += g.start[k];
  g.perm.resize(g.start.back());
  std::vector<uint32_t> pos(g.start.begin(), g.start.end() - 1);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t k = key(i);
    if (k < nkeys) g.perm[pos[k]++] = uint32_t(i);
  }
  return g;
}

// Groups by a wide key (sort); key UINT64_MAX leaves the element out. Group order = key order.
template <class KeyFn>
Groups sparse_groups(size_t n, KeyFn&& key) {
  std::vector<std::pair<uint64_t, uint32_t>> kv;
  kv.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const uint64_t k = key(i);
    if (k != UINT64_MAX) kv.emplace_back(k, uint32_t(i));
  }
  std::sort(kv.begin(), kv.end());
  Groups g;
  g.perm.resize(kv.size());
  g.start.push_back(0);
  for (size_t i = 0; i < kv.size(); ++i) {
    if (i > 0 && kv[i].first != kv[i - 1].first) g.start.push_back(uint32_t(i));
    g.perm[i] = kv[i].second;
  }
  g.start.push_back(uint32_t(kv.size()));
  if (kv.empty()) g.start.assign(1, 0);
  return g;
}

// A terminal's payoffs for each seat, from the game's own utility() on forced outcomes.
struct TermPay {
  uint8_t kind = 0;  // 0 fold (cards do not matter), 1 showdown, 2 EQR leaf (classes)
  std::array<double, 2> win{}, lose{}, tie{};  // per seat: it wins / loses / splits (fold: all equal)
  int32_t eqr = -1;  // index into Impl::eqr_ (per seat 169 x 169: own class x opponent class)
};

}  // namespace

struct HuFlopsEvaluator::Impl {
  const PreflopGame& g;
  ThreadPool* pool;
  int K = 0;
  bool post = false;
  uint32_t n_pre = 0;
  std::vector<double> pf;                 // P(flop)
  std::vector<double> inv_z;              // 1 / sum of valid (hand, hand) weight products on the flop
  std::vector<std::array<Card, 3>> flop;
  std::vector<std::array<Card, kTurns>> rest;  // per flop the cards left, ascending
  std::vector<double> class_pair;         // [c0 * 169 + c1]: P(seat 0 holds c0, seat 1 holds c1)
  std::array<size_t, 3> nb{}, ne{};       // boards and elements per level
  std::vector<CardMask> mask0, mask1, mask2;
  std::array<std::array<double, H>, 2> w{};  // per seat hand weights (1 for a full range)
  std::array<std::vector<uint16_t>, 3> bk;   // the street's bucket per element (kNoBucket on the board)
  std::array<uint32_t, 3> nbk{};
  std::vector<uint16_t> ord2, rk2;        // per river board: the 1,081 live hands by rank ascending, their ranks
  Groups pre;                             // level 0 by class (preflop infosets)
  std::array<Groups, 3> ir, pr;           // postflop infosets: abstract (bucket), perfect recall (bucket sequence)
  std::vector<TermPay> pay;               // per public node (terminals)
  std::vector<std::array<std::vector<double>, 2>> eqr;
  int64_t river_nodes = 0;
  mutable std::atomic<uint64_t> peak{0};

  Impl(const PreflopGame& game, ThreadPool* p);
  void build_boards();
  void build_class_pairs();
  void build_buckets();
  void build_ranks();
  void build_groups();
  void build_payoffs();
  uint64_t bytes() const;

  // ---- one evaluation
  struct Pass;
  FlopsEval evaluate(const Policy& pol, const FlopsEvalOptions& opt) const;

  // child board of board b at level L (L -> L + 1), j-th next card; and that card
  size_t child_board(int L, size_t b, int j) const { return b * size_t(L == 0 ? kTurns : kRivers) + size_t(j); }
  Card next_card(int L, size_t b, int j) const {
    if (L == 0) return rest[b][size_t(j)];
    const size_t f = b / kTurns;
    const int ti = int(b % kTurns);
    return rest[f][size_t(j < ti ? j : j + 1)];
  }
  CardMask board_mask(int L, size_t b) const { return L == 0 ? mask0[b] : L == 1 ? mask1[b] : mask2[b]; }
};

HuFlopsEvaluator::Impl::Impl(const PreflopGame& game, ThreadPool* p) : g(game), pool(p) {
  const GameSettings& s = g.settings();
  if (g.num_players() != 2) throw std::invalid_argument("the flop-set evaluator needs two seats");
  if (s.flops.empty()) throw std::invalid_argument("the flop-set evaluator needs a restricted flop set");
  if (s.hu_combo) throw std::invalid_argument("the flop-set evaluator needs dealt showdowns (no hu_combo)");
  if (s.model != TerminalModel::kTrueGame) throw std::invalid_argument("the flop-set evaluator plays the true game");
  post = g.has_postflop();
  n_pre = g.preflop_nodes();
  K = int(s.flops.size());
  double tw = 0;
  for (const auto& f : s.flops) tw += f.weight;
  for (const auto& f : s.flops) {
    pf.push_back(f.weight / tw);
    flop.push_back(f.cards);
  }
  for (int seat = 0; seat < 2; ++seat)
    for (int h = 0; h < H; ++h)
      w[size_t(seat)][size_t(h)] = s.weights.empty() ? 1.0 : double(s.weights[size_t(seat)][size_t(h)]);
  build_boards();
  build_class_pairs();
  if (post) build_buckets();
  build_ranks();
  build_groups();
  build_payoffs();
  for (uint32_t i = n_pre; i < g.tree().size(); ++i)
    if (g.street_slot(i) == 2) ++river_nodes;
}

void HuFlopsEvaluator::Impl::build_boards() {
  nb = {size_t(K), size_t(K) * kTurns, size_t(K) * kTurns * kRivers};
  for (int L = 0; L < 3; ++L) ne[size_t(L)] = nb[size_t(L)] * H;
  rest.resize(size_t(K));
  mask0.resize(nb[0]);
  inv_z.resize(size_t(K));
  for (int f = 0; f < K; ++f) {
    const CardMask m = card_bit(flop[size_t(f)][0]) | card_bit(flop[size_t(f)][1]) | card_bit(flop[size_t(f)][2]);
    mask0[size_t(f)] = m;
    int j = 0;
    for (int c = 0; c < kNumCards; ++c)
      if (!((m >> c) & 1)) rest[size_t(f)][size_t(j++)] = Card(c);
    // Z_f = sum over valid (h0, h1) of w0(h0) w1(h1), by blocker sums.
    double W1 = 0, W1c[kNumCards] = {};
    for (int o = 0; o < H; ++o) {
      if (combo_mask(o) & m) continue;
      W1 += w[1][size_t(o)];
      W1c[c1_of(o)] += w[1][size_t(o)];
      W1c[c2_of(o)] += w[1][size_t(o)];
    }
    double z = 0;
    for (int h = 0; h < H; ++h) {
      if (combo_mask(h) & m) continue;
      z += w[0][size_t(h)] * (W1 - W1c[c1_of(h)] - W1c[c2_of(h)] + w[1][size_t(h)]);
    }
    if (!(z > 0)) throw std::invalid_argument("the seats' ranges cannot be dealt around a flop of the set");
    inv_z[size_t(f)] = 1.0 / z;
  }
  mask1.resize(nb[1]);
  for (size_t b = 0; b < nb[0]; ++b)
    for (int j = 0; j < kTurns; ++j) mask1[child_board(0, b, j)] = mask0[b] | card_bit(next_card(0, b, j));
  mask2.resize(nb[2]);
  for (size_t b = 0; b < nb[1]; ++b)
    for (int j = 0; j < kRivers; ++j) mask2[child_board(1, b, j)] = mask1[b] | card_bit(next_card(1, b, j));
}

// The deal's joint class distribution: sum over flops of P(flop) / Z_flop x w0(h0) w1(h1) over the valid hand
// pairs (disjoint, off the flop), summed into (class of h0, class of h1).
void HuFlopsEvaluator::Impl::build_class_pairs() {
  class_pair.assign(size_t(KC) * KC, 0.0);
  for (int f = 0; f < K; ++f) {
    const CardMask m = mask0[size_t(f)];
    const double scale = pf[size_t(f)] * inv_z[size_t(f)];
    for (int h0 = 0; h0 < H; ++h0) {
      const double w0 = w[0][size_t(h0)];
      if (!(w0 > 0) || (combo_mask(h0) & m)) continue;
      const CardMask m0 = m | combo_mask(h0);
      double* row = class_pair.data() + size_t(kComboClass[size_t(h0)]) * KC;
      for (int h1 = 0; h1 < H; ++h1) {
        const double w1 = w[1][size_t(h1)];
        if (!(w1 > 0) || (combo_mask(h1) & m0)) continue;
        row[kComboClass[size_t(h1)]] += scale * w0 * w1;
      }
    }
  }
}

void HuFlopsEvaluator::Impl::build_buckets() {
  const Bucketing& bkt = *g.buckets();
  for (int L = 0; L < 3; ++L) {
    nbk[size_t(L)] = bkt.buckets(L);
    bk[size_t(L)].resize(ne[size_t(L)]);
  }
  // The board's cards in deal order: flop, turn, river (the river index takes the five as a set, the turn index
  // the four; the game looks up the same way).
  auto cards_of = [&](int L, size_t b, std::array<Card, 5>& c) {
    size_t b2 = b;
    std::array<size_t, 3> chain{};
    for (int l = L; l >= 0; --l) {
      chain[size_t(l)] = b2;
      if (l > 0) b2 /= size_t(l == 1 ? kTurns : kRivers);
    }
    const size_t f = chain[0];
    c[0] = flop[f][0];
    c[1] = flop[f][1];
    c[2] = flop[f][2];
    if (L >= 1) c[3] = next_card(0, f, int(chain[1] % kTurns));
    if (L >= 2) c[4] = next_card(1, chain[1], int(chain[2] % kRivers));
  };
  for (int L = 0; L < 3; ++L) {
    par(pool, nb[size_t(L)], 16, [&](size_t b0, size_t b1) {
      std::array<Card, 5> c{};
      for (size_t b = b0; b < b1; ++b) {
        cards_of(L, b, c);
        bkt.board_buckets(std::span<const Card>(c.data(), size_t(3 + L)),
                          std::span<uint16_t>(bk[size_t(L)].data() + b * H, H));
      }
    });
  }
}

void HuFlopsEvaluator::Impl::build_ranks() {
  ord2.resize(nb[2] * kValid5);
  rk2.resize(nb[2] * kValid5);
  par(pool, nb[2], 16, [&](size_t b0, size_t b1) {
    std::array<std::pair<uint16_t, uint16_t>, H> tmp{};
    std::array<Card, 5> c{};
    for (size_t b = b0; b < b1; ++b) {
      const CardMask m = mask2[b];
      int j = 0;
      for (int x = 0; x < kNumCards; ++x)
        if ((m >> x) & 1) c[size_t(j++)] = Card(x);
      const BoardEval ev(std::span<const Card>(c.data(), 5));
      int n = 0;
      for (int h = 0; h < H; ++h) {
        if (combo_mask(h) & m) continue;
        tmp[size_t(n++)] = {ev.rank(combo_hole(h)), uint16_t(h)};
      }
      if (n != kValid5) throw std::logic_error("flop-set evaluator: a river board must leave 1,081 hands");
      std::sort(tmp.begin(), tmp.begin() + n);
      for (int i = 0; i < n; ++i) {
        ord2[b * kValid5 + size_t(i)] = tmp[size_t(i)].second;
        rk2[b * kValid5 + size_t(i)] = tmp[size_t(i)].first;
      }
    }
  });
}

void HuFlopsEvaluator::Impl::build_groups() {
  pre = dense_groups(ne[0], KC, [&](size_t i) {
    const int h = int(i % H);
    return (combo_mask(h) & mask0[i / H]) ? uint32_t(KC) : uint32_t(kComboClass[size_t(h)]);
  });
  if (!post) return;
  for (int L = 0; L < 3; ++L)
    ir[size_t(L)] = dense_groups(ne[size_t(L)], nbk[size_t(L)], [&](size_t i) {
      const uint16_t b = bk[size_t(L)][i];
      return b == cardabs::kNoBucket ? UINT32_MAX : uint32_t(b);
    });
  // Perfect recall: (class, flop bucket, turn bucket, river bucket) up to this street.
  const uint64_t B0 = nbk[0], B1 = nbk[1], B2 = nbk[2];
  pr[0] = sparse_groups(ne[0], [&](size_t i) -> uint64_t {
    const uint16_t b = bk[0][i];
    if (b == cardabs::kNoBucket) return UINT64_MAX;
    return uint64_t(kComboClass[i % H]) * B0 + b;
  });
  pr[1] = sparse_groups(ne[1], [&](size_t i) -> uint64_t {
    const uint16_t b = bk[1][i];
    if (b == cardabs::kNoBucket) return UINT64_MAX;
    const size_t h = i % H, b1 = i / H, f = b1 / kTurns;
    return (uint64_t(kComboClass[h]) * B0 + bk[0][f * H + h]) * B1 + b;
  });
  pr[2] = sparse_groups(ne[2], [&](size_t i) -> uint64_t {
    const uint16_t b = bk[2][i];
    if (b == cardabs::kNoBucket) return UINT64_MAX;
    const size_t h = i % H, b2 = i / H, b1 = b2 / kRivers, f = b1 / kTurns;
    return ((uint64_t(kComboClass[h]) * B0 + bk[0][f * H + h]) * B1 + bk[1][b1 * H + h]) * B2 + b;
  });
}

void HuFlopsEvaluator::Impl::build_payoffs() {
  const PublicTree& t = g.tree();
  pay.resize(t.size());
  for (uint32_t node = 0; node < t.size(); ++node) {
    if (t.node(node).kind != NodeKind::kTerminal) continue;
    TermPay tp;
    const int32_t ti = node < n_pre ? g.terminal_of(node) : -1;
    if (ti >= 0 && g.terminals()[size_t(ti)].eqr) {
      tp.kind = 2;
      tp.eqr = int32_t(eqr.size());
      std::array<std::vector<double>, 2> m;
      for (int s = 0; s < 2; ++s) m[size_t(s)].resize(size_t(KC) * KC);
      Deal d{};
      for (int a = 0; a < KC; ++a)
        for (int b = 0; b < KC; ++b) {
          d.cls[0] = uint8_t(a);
          d.cls[1] = uint8_t(b);
          // m[s][own x 169 + other]
          m[0][size_t(a) * KC + size_t(b)] = g.utility(node, 0, d);
          m[1][size_t(b) * KC + size_t(a)] = g.utility(node, 1, d);
        }
      eqr.push_back(std::move(m));
      pay[node] = tp;
      continue;
    }
    // Outcomes: seat 0 wins, seat 1 wins, a split (ranks forced; nothing else of the deal is read).
    std::array<std::array<double, 2>, 3> u{};
    for (int o = 0; o < 3; ++o) {
      Deal d{};
      d.ranked = 3;
      d.rank[0] = o == 1 ? 1 : 2;
      d.rank[1] = o == 0 ? 1 : 2;
      for (int s = 0; s < 2; ++s) u[size_t(o)][size_t(s)] = g.utility(node, s, d);
    }
    for (int s = 0; s < 2; ++s) {
      tp.win[size_t(s)] = u[size_t(s)][size_t(s)];
      tp.lose[size_t(s)] = u[size_t(1 - s)][size_t(s)];
      tp.tie[size_t(s)] = u[2][size_t(s)];
    }
    bool fold = true;
    for (int s = 0; s < 2; ++s)
      fold = fold && tp.win[size_t(s)] == tp.lose[size_t(s)] && tp.win[size_t(s)] == tp.tie[size_t(s)];
    tp.kind = fold ? 0 : 1;
    pay[node] = tp;
  }
}

uint64_t HuFlopsEvaluator::Impl::bytes() const {
  uint64_t b = (ord2.size() + rk2.size()) * 2 + pay.size() * sizeof(TermPay) + class_pair.size() * 8;
  for (int L = 0; L < 3; ++L) b += bk[size_t(L)].size() * 2;
  auto gb = [](const Groups& x) { return (x.perm.size() + x.start.size()) * 4; };
  b += gb(pre);
  for (int L = 0; L < 3; ++L) b += gb(ir[size_t(L)]) + gb(pr[size_t(L)]);
  for (const auto& m : eqr) b += (m[0].size() + m[1].size()) * 8;
  return b;
}

// ---------------------------------------------------------------------------------------------------------------
// One responder's walk.

struct HuFlopsEvaluator::Impl::Pass {
  const Impl& I;
  const Policy& pol;
  BufPool& pool_;
  int p = 0, q = 1;
  bool want_val = false, want_pr = false, want_ir = false;
  // IR own reach: from the profile (sweep 0) or from prev picks (later sweeps).
  const std::vector<std::vector<uint8_t>>* prev = nullptr;
  std::vector<std::vector<uint8_t>>* picks = nullptr;
  FlopsEval* rec = nullptr;  // records preflop action values (value pass)
  const PublicTree& t;

  struct Outs {
    Buf val, pr, ir;
  };

  Pass(const Impl& impl, const Policy& pl, BufPool& bp, int seat)
      : I(impl), pol(pl), pool_(bp), p(seat), q(1 - seat), t(impl.g.tree()) {}

  Buf zeros(int L) {
    Buf b = pool_.get(L);
    double* x = b.get();
    par(I.pool, I.nb[size_t(L)], 64, [&](size_t b0, size_t b1) { std::fill(x + b0 * H, x + b1 * H, 0.0); });
    return b;
  }

  // The node's action probabilities per key: preflop by class from the profile, postflop by bucket from the policy.
  std::vector<double> sigma_table(uint32_t node, uint32_t k) const {
    const PublicNode& nd = t.node(node);
    std::vector<double> s(size_t(nd.num_classes) * k);
    if (node < I.n_pre) {
      const rules::PreflopTree& rt = I.g.rules_tree();
      const double* row = pol.preflop.data() + size_t(KC) * size_t(rt.action_offset(rt.node(int32_t(node)).decision));
      std::copy(row, row + s.size(), s.begin());
    } else {
      for (uint32_t b = 0; b < nd.num_classes; ++b) pol.postflop->row(node, b, s.data() + size_t(b) * k);
    }
    return s;
  }
  // The key of element i at this node: the class preflop, the bucket postflop (kNoBucket when blocked).
  uint32_t key(uint32_t node, int L, size_t i) const {
    if (node < I.n_pre) return uint32_t(kComboClass[i % H]);
    return I.bk[size_t(L)][i];
  }
  bool blocked(int L, size_t i) const { return (combo_mask(int(i % H)) & I.board_mask(L, i / H)) != 0; }

  Outs walk(uint32_t node, int L, const double* r, const double* own);
  Buf terminal(uint32_t node, int L, const double* r);
  std::array<double, KC> class_sums(const double* x) const;
  Buf opponent_mass(const double* r);
  void combine(const Groups& G, const std::vector<const double*>& U, const double* own, double* out,
               std::vector<uint8_t>* pick) const;
  void combine_buckets(int L, const std::vector<const double*>& U, const double* own, double* out,
                       std::vector<uint8_t>* pick) const;
  void record(uint32_t node, const double* r, const std::vector<Outs>& oa);
  void fold_kernel(int L, size_t b, const double* r, double V, double* u) const;
  void showdown_kernel(size_t b2, const double* r, double W, double Lo, double T, double scale, double* u) const;
  Buf expand(int L, const double* r, double scale);
  Buf collapse(int L, const double* u);
  Outs decision(uint32_t node, int L, const double* r, const double* own);
};

void HuFlopsEvaluator::Impl::Pass::fold_kernel(int L, size_t b, const double* r, double V, double* u) const {
  const CardMask m = I.board_mask(L, b);
  const double* rb = r + b * H;
  double* ub = u + b * H;
  double A = 0, Ac[kNumCards] = {};
  for (int o = 0; o < H; ++o) {
    const double x = rb[o];
    if (x == 0) continue;
    A += x;
    Ac[c1_of(o)] += x;
    Ac[c2_of(o)] += x;
  }
  for (int h = 0; h < H; ++h) {
    if (combo_mask(h) & m) {
      ub[h] = 0;
      continue;
    }
    ub[h] = V * (A - Ac[c1_of(h)] - Ac[c2_of(h)] + rb[h]);
  }
}

// u[h] += scale x (W x reach of weaker hands + Lo x stronger + T x equal), over the board's live hands, blockers
// removed (a hand sharing a card with h is not an opponent of h). r and u point at the hand-indexed slices.
void HuFlopsEvaluator::Impl::Pass::showdown_kernel(size_t b2, const double* r, double W, double Lo, double T,
                                                    double scale, double* u) const {
  const uint16_t* ord = I.ord2.data() + b2 * kValid5;
  const uint16_t* rk = I.rk2.data() + b2 * kValid5;
  double A = 0, Ac[kNumCards] = {};
  for (int j = 0; j < kValid5; ++j) {
    const int o = ord[j];
    const double x = r[o];
    A += x;
    Ac[c1_of(o)] += x;
    Ac[c2_of(o)] += x;
  }
  double less = 0, lessc[kNumCards] = {}, Gc[kNumCards] = {};
  int j = 0;
  while (j < kValid5) {
    int e = j;
    double G = 0;
    while (e < kValid5 && rk[e] == rk[j]) {
      const int o = ord[e];
      const double x = r[o];
      G += x;
      Gc[c1_of(o)] += x;
      Gc[c2_of(o)] += x;
      ++e;
    }
    for (int m = j; m < e; ++m) {
      const int h = ord[m];
      const int a = c1_of(h), b = c2_of(h);
      const double x = r[h];
      const double all = A - Ac[a] - Ac[b] + x;
      const double lt = less - lessc[a] - lessc[b];
      const double eq = G - Gc[a] - Gc[b] + x;
      const double gt = all - lt - eq;
      u[h] += scale * (W * lt + Lo * gt + T * eq);
    }
    for (int m = j; m < e; ++m) {
      const int h = ord[m];
      const double x = r[h];
      less += x;
      lessc[c1_of(h)] += x;
      lessc[c2_of(h)] += x;
      Gc[c1_of(h)] = 0;
      Gc[c2_of(h)] = 0;
    }
    j = e;
  }
}

Buf HuFlopsEvaluator::Impl::Pass::expand(int L, const double* r, double scale) {
  const ProfScope ps_(kPExpand);
  Buf out = pool_.get(L + 1);
  double* o = out.get();
  const int nn = L == 0 ? kTurns : kRivers;
  par(I.pool, I.nb[size_t(L)] * size_t(nn), 32, [&](size_t c0, size_t c1) {
    for (size_t c = c0; c < c1; ++c) {
      const size_t b = c / size_t(nn);
      const int j = int(c % size_t(nn));
      const CardMask cm = card_bit(I.next_card(L, b, j));
      const double* rb = r + b * H;
      double* ob = o + c * H;  // child board index = b * nn + j = c
      for (int h = 0; h < H; ++h) ob[h] = (combo_mask(h) & cm) ? 0.0 : rb[h] * scale;
    }
  });
  return out;
}

Buf HuFlopsEvaluator::Impl::Pass::collapse(int L, const double* u) {
  const ProfScope ps_(kPCollapse);
  Buf out = pool_.get(L);
  double* o = out.get();
  const int nn = L == 0 ? kTurns : kRivers;
  par(I.pool, I.nb[size_t(L)], 4, [&](size_t b0, size_t b1) {
    for (size_t b = b0; b < b1; ++b) {
      double* ob = o + b * H;
      std::fill(ob, ob + H, 0.0);
      for (int j = 0; j < nn; ++j) {
        const double* ub = u + (b * size_t(nn) + size_t(j)) * H;
        for (int h = 0; h < H; ++h) ob[h] += ub[h];
      }
    }
  });
  return out;
}

Buf HuFlopsEvaluator::Impl::Pass::terminal(uint32_t node, int L, const double* r) {
  const TermPay& tp = I.pay[node];
  Buf u = pool_.get(L);
  double* ux = u.get();
  if (tp.kind == 0) {
    const ProfScope ps_(kPFold);
    const double V = tp.win[size_t(p)];
    par(I.pool, I.nb[size_t(L)], 16, [&](size_t b0, size_t b1) {
      for (size_t b = b0; b < b1; ++b) fold_kernel(L, b, r, V, ux);
    });
    return u;
  }
  if (tp.kind == 2) {  // EQR leaf: a function of the two classes
    if (L != 0) throw std::logic_error("flop-set evaluator: an EQR leaf below the flop");
    const std::vector<double>& M = I.eqr[size_t(tp.eqr)][size_t(p)];
    par(I.pool, I.nb[0] * H, 64, [&](size_t i0, size_t i1) {
      for (size_t i = i0; i < i1; ++i) {
        const size_t f = i / H;
        const int h = int(i % H);
        const CardMask hm = combo_mask(h);
        if (hm & I.mask0[f]) {
          ux[i] = 0;
          continue;
        }
        const double* rf = r + f * H;
        const double* row = M.data() + size_t(kComboClass[size_t(h)]) * KC;
        double s = 0;
        for (int o = 0; o < H; ++o)
          if (rf[o] != 0 && !(combo_mask(o) & hm)) s += rf[o] * row[kComboClass[size_t(o)]];
        ux[i] = s;
      }
    });
    return u;
  }
  const double W = tp.win[size_t(p)], Lo = tp.lose[size_t(p)], T = tp.tie[size_t(p)];
  const ProfScope ps_(L == 2 ? kPShowdown : kPAllin);
  if (L == 2) {
    par(I.pool, I.nb[2], 16, [&](size_t b0, size_t b1) {
      for (size_t b = b0; b < b1; ++b) {
        std::fill(ux + b * H, ux + (b + 1) * H, 0.0);
        showdown_kernel(b, r + b * H, W, Lo, T, 1.0, ux + b * H);
      }
    });
    return u;
  }
  if (L != 0) throw std::logic_error("flop-set evaluator: a showdown on the turn");
  // A showdown before the flop (an all-in, or a flop root without postflop): every ordered (turn, river) of the
  // flop's 49 cards; for a valid (hand, hand) pair 45 x 44 of them miss both hands.
  u.reset();
  Buf u1 = pool_.get(1);
  double* u1x = u1.get();
  const double scale = 1.0 / (45.0 * 44.0);
  par(I.pool, I.nb[1], 4, [&](size_t b0, size_t b1) {
    for (size_t b = b0; b < b1; ++b) {
      double* ub = u1x + b * H;
      std::fill(ub, ub + H, 0.0);
      const double* rf = r + (b / kTurns) * H;
      for (int j = 0; j < kRivers; ++j) showdown_kernel(b * kRivers + size_t(j), rf, W, Lo, T, scale, ub);
    }
  });
  return collapse(0, u1x);
}

std::array<double, KC> HuFlopsEvaluator::Impl::Pass::class_sums(const double* x) const {
  std::array<double, KC> s{};
  par(I.pool, KC, 1, [&](size_t c0, size_t c1) {
    for (size_t c = c0; c < c1; ++c) {
      double a = 0;
      for (uint32_t j = I.pre.start[c]; j < I.pre.start[c + 1]; ++j) {
        const uint32_t i = I.pre.perm[j];
        a += I.w[size_t(p)][i % H] * x[i];
      }
      s[c] = a;
    }
  });
  return s;
}

Buf HuFlopsEvaluator::Impl::Pass::opponent_mass(const double* r) {
  Buf u = pool_.get(0);
  double* ux = u.get();
  for (size_t b = 0; b < I.nb[0]; ++b) fold_kernel(0, b, r, 1.0, ux);
  return u;
}

// Per group (an infoset of the responder): the action with the largest sum over the members of hand weight x own
// reach (or 1: perfect recall, or a group the strategy above never reaches) x the action's value; out = that
// action's value for every member.
void HuFlopsEvaluator::Impl::Pass::combine(const Groups& G, const std::vector<const double*>& U, const double* own,
                                           double* out, std::vector<uint8_t>* pick) const {
  const ProfScope ps_(own ? kPCombineIr : kPCombinePr);
  const size_t k = U.size();
  const size_t ng = G.size();
  par(I.pool, ng, ng > 4096 ? 1024 : 1, [&](size_t g0, size_t g1) {
    double q[kMaxActions], qo[kMaxActions];
    for (size_t gi = g0; gi < g1; ++gi) {
      const uint32_t s = G.start[gi], e = G.start[gi + 1];
      if (s == e) continue;
      std::fill(q, q + k, 0.0);
      std::fill(qo, qo + k, 0.0);
      bool reached = false;
      for (uint32_t j = s; j < e; ++j) {
        const uint32_t i = G.perm[j];
        const double wt = I.w[size_t(p)][i % H];
        for (size_t a = 0; a < k; ++a) q[a] += wt * U[a][i];
        if (own) {
          const double ow = own[i];
          if (ow > 0) {
            reached = true;
            for (size_t a = 0; a < k; ++a) qo[a] += wt * ow * U[a][i];
          }
        }
      }
      const double* use = reached ? qo : q;
      size_t best = 0;
      for (size_t a = 1; a < k; ++a)
        if (use[a] > use[best]) best = a;
      for (uint32_t j = s; j < e; ++j) {
        const uint32_t i = G.perm[j];
        out[i] = U[best][i];
      }
      if (pick) (*pick)[gi] = uint8_t(best);
    }
  });
}

// combine() for the abstract (bucket) groups postflop, in element order: a bucket's members are spread over every
// board, so visiting them group by group reads each value vector about 8 times over (one cache line per member);
// here every chunk of boards sums its members' action values per bucket, the chunks are added in a fixed order
// (the result does not depend on the thread count), and the picks are written back in element order.
void HuFlopsEvaluator::Impl::Pass::combine_buckets(int L, const std::vector<const double*>& U, const double* own,
                                                   double* out, std::vector<uint8_t>* pick) const {
  const ProfScope ps_(kPCombineIr);
  const size_t k = U.size();
  const uint32_t nbk = I.nbk[size_t(L)];
  const uint16_t* bk = I.bk[size_t(L)].data();
  const size_t nb = I.nb[size_t(L)];
  constexpr size_t kChunk = 16;  // boards per partial sum
  const size_t nch = (nb + kChunk - 1) / kChunk;
  const size_t stride = size_t(nbk) * k;
  // Per chunk: [q | qo] per bucket and action, and whether a bucket has own reach in the chunk.
  std::vector<double> part(nch * 2 * stride, 0.0);
  std::vector<uint8_t> hit(nch * nbk, 0);
  par(I.pool, nch, 1, [&](size_t c0, size_t c1) {
    for (size_t c = c0; c < c1; ++c) {
      double* q = part.data() + c * 2 * stride;
      double* qo = q + stride;
      uint8_t* ht = hit.data() + c * nbk;
      const size_t e1 = std::min(nb, (c + 1) * kChunk) * H;
      for (size_t i = c * kChunk * H; i < e1; ++i) {
        const uint32_t b = bk[i];
        if (b >= nbk) continue;
        const double wt = I.w[size_t(p)][i % H];
        double* qb = q + size_t(b) * k;
        for (size_t a = 0; a < k; ++a) qb[a] += wt * U[a][i];
        if (own && own[i] > 0) {
          ht[b] = 1;
          const double ow = wt * own[i];
          double* qob = qo + size_t(b) * k;
          for (size_t a = 0; a < k; ++a) qob[a] += ow * U[a][i];
        }
      }
    }
  });
  std::vector<uint8_t> best(nbk, 0);
  par(I.pool, nbk, 16, [&](size_t b0, size_t b1) {
    double q[kMaxActions], qo[kMaxActions];
    for (size_t b = b0; b < b1; ++b) {
      std::fill(q, q + k, 0.0);
      std::fill(qo, qo + k, 0.0);
      bool reached = false;
      for (size_t c = 0; c < nch; ++c) {
        const double* pq = part.data() + c * 2 * stride + b * k;
        for (size_t a = 0; a < k; ++a) {
          q[a] += pq[a];
          qo[a] += pq[stride + a];
        }
        reached = reached || hit[c * nbk + b];
      }
      const double* use = reached ? qo : q;
      size_t bst = 0;
      for (size_t a = 1; a < k; ++a)
        if (use[a] > use[bst]) bst = a;
      best[b] = uint8_t(bst);
    }
  });
  par(I.pool, nb, 16, [&](size_t b0, size_t b1) {
    for (size_t i = b0 * H; i < b1 * H; ++i) out[i] = bk[i] < nbk ? U[best[bk[i]]][i] : 0.0;
  });
  if (pick) std::copy(best.begin(), best.end(), pick->begin());  // the bucket groups are numbered by bucket
}

HuFlopsEvaluator::Impl::Pass::Outs HuFlopsEvaluator::Impl::Pass::decision(uint32_t node, int L, const double* r,
                                                                         const double* own) {
  const PublicNode& nd = t.node(node);
  const uint32_t k = nd.num_children;
  const std::vector<double> sig = sigma_table(node, k);
  const size_t nb = I.nb[size_t(L)];
  if (nd.actor != p) {
    // The sum over the actions. A child's val / pr / ir are often one buffer (a terminal; a subtree without the
    // responder's decisions), so the sums share buffers while every child's do, and a sum is split off (copied)
    // when a child's stop sharing. The first child's buffers become the sums (nothing else holds them). This
    // halves the memory traffic of the river, which dominates.
    Outs acc;
    Buf ra = pool_.get(L);
    double* rax = ra.get();
    auto same = [](const Buf& x, const Buf& y) { return x && y && x.get() == y.get(); };
    auto copy = [&](const Buf& from) {
      Buf to = pool_.get(L);
      double* tx = to.get();
      const double* fx = from.get();
      par(I.pool, nb, 64, [&](size_t b0, size_t b1) { std::copy(fx + b0 * H, fx + b1 * H, tx + b0 * H); });
      return to;
    };
    auto add = [&](Buf& to, const Buf& from) {
      double* tx = to.get();
      const double* fx = from.get();
      par(I.pool, nb, 64, [&](size_t b0, size_t b1) {
        for (size_t i = b0 * H; i < b1 * H; ++i) tx[i] += fx[i];
      });
    };
    for (uint32_t a = 0; a < k; ++a) {
      {
        const ProfScope ps_(kPOppScale);
        par(I.pool, nb, 16, [&](size_t b0, size_t b1) {
          for (size_t i = b0 * H; i < b1 * H; ++i)
            rax[i] = r[i] == 0 ? 0.0 : r[i] * sig[size_t(key(node, L, i)) * k + a];
        });
      }
      Outs oa = walk(t.child(node, a), L, rax, own);
      const ProfScope ps_(kPOppSum);
      Buf* A[3] = {&acc.val, &acc.pr, &acc.ir};
      const Buf* C[3] = {&oa.val, &oa.pr, &oa.ir};
      if (a == 0) {
        for (int x = 0; x < 3; ++x) *A[x] = *C[x];
        continue;
      }
      // Split every sum this child stops sharing before any is added to (they may be one buffer).
      for (int x = 0; x < 3; ++x) {
        if (!*A[x]) continue;
        for (int y = 0; y < x; ++y)
          if (same(*A[y], *A[x]) && !same(*C[y], *C[x])) {
            *A[x] = copy(*A[x]);
            break;
          }
      }
      for (int x = 0; x < 3; ++x) {
        if (!*A[x]) continue;
        bool shared = false;
        for (int y = 0; y < x; ++y) shared = shared || same(*A[y], *A[x]);
        if (!shared) add(*A[x], *C[x]);
      }
    }
    return acc;
  }
  // The responder: every action's subtree, then the profile's mix, the perfect-recall best and the abstract best.
  std::vector<Outs> oa(k);
  for (uint32_t a = 0; a < k; ++a) {
    Buf owna;
    if (want_ir) {
      const ProfScope ps_(kPOwn);
      owna = pool_.get(L);
      double* ox = owna.get();
      const std::vector<uint8_t>* pv = prev ? &(*prev)[node] : nullptr;
      par(I.pool, nb, 16, [&](size_t b0, size_t b1) {
        for (size_t i = b0 * H; i < b1 * H; ++i) {
          if (blocked(L, i)) {
            ox[i] = 0;
            continue;
          }
          const uint32_t kk = key(node, L, i);
          const double step = pv ? ((*pv)[kk] == a ? 1.0 : 0.0) : sig[size_t(kk) * k + a];
          ox[i] = (own ? own[i] : 1.0) * step;
        }
      });
    }
    oa[a] = walk(t.child(node, a), L, r, owna ? owna.get() : nullptr);
  }
  Outs out;
  if (want_val) {
    const ProfScope ps_(kPMix);
    out.val = pool_.get(L);
    double* vx = out.val.get();
    par(I.pool, nb, 16, [&](size_t b0, size_t b1) {
      for (size_t i = b0 * H; i < b1 * H; ++i) {
        if (blocked(L, i)) {
          vx[i] = 0;
          continue;
        }
        const double* row = sig.data() + size_t(key(node, L, i)) * k;
        double s = 0;
        for (uint32_t a = 0; a < k; ++a) s += row[a] * oa[a].val.get()[i];
        vx[i] = s;
      }
    });
    if (rec && node < I.n_pre) record(node, r, oa);
  }
  const Groups& gir = node < I.n_pre ? I.pre : I.ir[size_t(L)];
  const Groups& gpr = node < I.n_pre ? I.pre : I.pr[size_t(L)];
  if (want_pr) {
    out.pr = zeros(L);
    std::vector<const double*> U(k);
    for (uint32_t a = 0; a < k; ++a) U[a] = oa[a].pr.get();
    combine(gpr, U, nullptr, out.pr.get(), nullptr);
  }
  if (want_ir) {
    std::vector<const double*> U(k);
    for (uint32_t a = 0; a < k; ++a) U[a] = oa[a].ir.get();
    std::vector<uint8_t>* pk = nullptr;
    if (picks) {
      (*picks)[node].assign(gir.size(), 0);
      pk = &(*picks)[node];
    }
    if (node < I.n_pre) {
      out.ir = zeros(L);
      combine(gir, U, own, out.ir.get(), pk);
    } else {
      out.ir = pool_.get(L);  // every element written
      combine_buckets(L, U, own, out.ir.get(), pk);
    }
  }
  return out;
}

// Preflop action values and the opponent's reach mass per class at one of the responder's decisions.
void HuFlopsEvaluator::Impl::Pass::record(uint32_t node, const double* r, const std::vector<Outs>& oa) {
  const rules::PreflopTree& rt = I.g.rules_tree();
  const rules::Node& rn = rt.node(int32_t(node));
  const size_t k = rn.num_edges;
  const size_t base = size_t(KC) * size_t(rt.action_offset(rn.decision));
  const std::vector<double>& cp = rec->class_prob[size_t(p)];
  Buf m = opponent_mass(r);
  const std::array<double, KC> ms = class_sums(m.get());
  for (int c = 0; c < KC; ++c)
    rec->opp_mass[size_t(rn.decision) * KC + size_t(c)] = cp[size_t(c)] > 0 ? ms[size_t(c)] / cp[size_t(c)] : 0.0;
  for (size_t a = 0; a < k; ++a) {
    const std::array<double, KC> s = class_sums(oa[a].val.get());
    for (int c = 0; c < KC; ++c)
      rec->action_cfv[base + size_t(c) * k + a] = cp[size_t(c)] > 0 ? s[size_t(c)] / cp[size_t(c)] : 0.0;
  }
}

HuFlopsEvaluator::Impl::Pass::Outs HuFlopsEvaluator::Impl::Pass::walk(uint32_t node, int L, const double* r,
                                                                     const double* own) {
  const PublicNode& nd = t.node(node);
  if (nd.kind == NodeKind::kTerminal) {
    Buf u = terminal(node, L, r);
    Outs o;
    if (want_val) o.val = u;
    if (want_pr) o.pr = u;
    if (want_ir) o.ir = u;
    return o;
  }
  if (nd.kind == NodeKind::kChance) {
    if (node < I.n_pre) return walk(t.child(node, 0), L, r, own);  // a flop root: the flop is in the deal already
    if (L >= 2) throw std::logic_error("flop-set evaluator: a chance node below the river");
    Buf r2 = expand(L, r, L == 0 ? 1.0 / 45.0 : 1.0 / 44.0);
    Buf own2;
    if (own) own2 = expand(L, own, 1.0);
    Outs c = walk(t.child(node, 0), L + 1, r2.get(), own2.get());
    r2.reset();
    own2.reset();
    Outs o;
    const Buf* src[3] = {&c.val, &c.pr, &c.ir};
    Buf* dst[3] = {&o.val, &o.pr, &o.ir};
    for (int x = 0; x < 3; ++x) {
      if (!*src[x]) continue;
      for (int y = 0; y < x; ++y)
        if (*src[y] && src[y]->get() == src[x]->get()) *dst[x] = *dst[y];
      if (!*dst[x]) *dst[x] = collapse(L, src[x]->get());
    }
    return o;
  }
  if (node >= I.n_pre && I.g.street_slot(node) != L)
    throw std::logic_error("flop-set evaluator: a decision on the wrong street");
  return decision(node, L, r, own);
}

FlopsEval HuFlopsEvaluator::Impl::evaluate(const Policy& pol, const FlopsEvalOptions& opt) const {
  const auto t0 = std::chrono::steady_clock::now();
  if (post && !pol.postflop) throw std::invalid_argument("the flop-set evaluator needs the postflop strategy");
  const rules::PreflopTree& rt = g.rules_tree();
  if (pol.preflop.size() != size_t(KC) * size_t(rt.counts().actions))
    throw std::invalid_argument("profile size does not match the tree");
  BufPool bp(ne);
  FlopsEval ev;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  ev.br_pr = {nan, nan};
  ev.br_ir = {nan, nan};
  ev.action_cfv.assign(pol.preflop.size(), 0.0);
  ev.opp_mass.assign(size_t(rt.counts().decisions) * KC, 0.0);
  const size_t N = g.tree().size();
  for (int p = 0; p < 2; ++p) {
    const int q = 1 - p;
    Buf r0 = bp.get(0);
    for (size_t f = 0; f < nb[0]; ++f)
      for (int o = 0; o < H; ++o)
        r0.get()[f * H + size_t(o)] =
            (combo_mask(o) & mask0[f]) ? 0.0 : pf[f] * inv_z[f] * w[size_t(q)][size_t(o)];
    Pass ps(*this, pol, bp, p);
    ps.want_val = true;
    ps.want_pr = opt.pr_best_response;
    ps.want_ir = opt.ir_sweeps > 0;
    ps.rec = &ev;
    {
      Buf m = ps.opponent_mass(r0.get());
      const auto cp = ps.class_sums(m.get());
      ev.class_prob[size_t(p)].assign(cp.begin(), cp.end());
    }
    std::vector<std::vector<uint8_t>> picks(N), prev;
    ps.picks = &picks;
    auto total = [&](const Buf& u) {
      double s = 0;
      for (size_t f = 0; f < nb[0]; ++f)
        for (int h = 0; h < H; ++h) s += w[size_t(p)][size_t(h)] * u.get()[f * H + size_t(h)];
      return s;
    };
    {
      Pass::Outs o = ps.walk(0, 0, r0.get(), nullptr);
      ev.value[size_t(p)] = total(o.val);
      const auto cv = ps.class_sums(o.val.get());
      ev.class_value[size_t(p)].resize(KC);
      for (int c = 0; c < KC; ++c)
        ev.class_value[size_t(p)][size_t(c)] =
            ev.class_prob[size_t(p)][size_t(c)] > 0 ? cv[size_t(c)] / ev.class_prob[size_t(p)][size_t(c)] : nan;
      if (o.pr) ev.br_pr[size_t(p)] = total(o.pr);
      if (o.ir) ev.br_ir_sweeps[size_t(p)].push_back(total(o.ir));
    }
    for (int s = 1; s < opt.ir_sweeps; ++s) {
      prev.swap(picks);
      picks.assign(N, {});
      Pass ps2(*this, pol, bp, p);
      ps2.want_ir = true;
      ps2.prev = &prev;
      ps2.picks = &picks;
      Pass::Outs o = ps2.walk(0, 0, r0.get(), nullptr);
      ev.br_ir_sweeps[size_t(p)].push_back(total(o.ir));
    }
    if (!ev.br_ir_sweeps[size_t(p)].empty()) ev.br_ir[size_t(p)] = ev.br_ir_sweeps[size_t(p)].back();
    if (opt.keep_ir_strategy && opt.ir_sweeps > 0) ev.ir_pick[size_t(p)] = std::move(picks);
  }
  uint64_t pk = peak.load();
  while (bp.peak() > pk && !peak.compare_exchange_weak(pk, bp.peak())) {
  }
  ev.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (g_prof_on) {
    std::fprintf(stderr, "flop-set evaluator profile (%.2f s, cumulative):", ev.seconds);
    for (int i = 0; i < kPNum; ++i) std::fprintf(stderr, " %s %.2f", kProfName[i], double(g_prof[size_t(i)]) * 1e-9);
    std::fprintf(stderr, "\n");
  }
  return ev;
}

// ---------------------------------------------------------------------------------------------------------------

HuFlopsEvaluator::HuFlopsEvaluator(const PreflopGame& game, ThreadPool* pool)
    : impl_(std::make_unique<Impl>(game, pool)) {}
HuFlopsEvaluator::~HuFlopsEvaluator() = default;
FlopsEval HuFlopsEvaluator::evaluate(const Policy& policy, const FlopsEvalOptions& opt) const {
  return impl_->evaluate(policy, opt);
}
uint64_t HuFlopsEvaluator::bytes() const { return impl_->bytes(); }
uint64_t HuFlopsEvaluator::peak_bytes() const { return impl_->peak.load(); }
int HuFlopsEvaluator::flops() const { return impl_->K; }
const std::vector<double>& HuFlopsEvaluator::class_pair_prob() const { return impl_->class_pair; }
int64_t HuFlopsEvaluator::river_nodes() const { return impl_->river_nodes; }

// ---------------------------------------------------------------------------------------------------------------

uint64_t TablePolicy::size_for(const PreflopGame& game) {
  const PublicTree& t = game.tree();
  uint64_t n = 0;
  for (uint32_t i = game.preflop_nodes(); i < t.size(); ++i) {
    const PublicNode& nd = t.node(i);
    if (nd.kind == NodeKind::kDecision) n += uint64_t(nd.num_classes) * nd.num_children;
  }
  return n;
}

TablePolicy::TablePolicy(const PreflopGame& game, std::vector<float> rows) : rows_(std::move(rows)) {
  const PublicTree& t = game.tree();
  offset_.assign(t.size(), UINT64_MAX);
  k_.assign(t.size(), 0);
  uint64_t off = 0;
  for (uint32_t i = game.preflop_nodes(); i < t.size(); ++i) {
    const PublicNode& nd = t.node(i);
    if (nd.kind != NodeKind::kDecision) continue;
    offset_[i] = off;
    k_[i] = uint8_t(nd.num_children);
    off += uint64_t(nd.num_classes) * nd.num_children;
  }
  if (rows_.size() != off)
    throw std::invalid_argument("postflop table has " + std::to_string(rows_.size()) + " entries, the game needs " +
                                std::to_string(off));
}

TablePolicy TablePolicy::of_engine(const Engine& e) {
  const PreflopGame& game = e.game();
  const PublicTree& t = game.tree();
  std::vector<float> rows;
  rows.reserve(size_for(game));
  double tmp[kMaxActions];
  for (uint32_t i = game.preflop_nodes(); i < t.size(); ++i) {
    const PublicNode& nd = t.node(i);
    if (nd.kind != NodeKind::kDecision) continue;
    for (uint32_t b = 0; b < nd.num_classes; ++b) {
      e.average_strategy(int32_t(i), int(b), tmp);
      for (uint32_t a = 0; a < nd.num_children; ++a) rows.push_back(float(tmp[a]));
    }
  }
  return TablePolicy(game, std::move(rows));
}

void TablePolicy::row(uint32_t node, uint32_t bucket, double* out) const {
  const uint32_t k = k_[node];
  const float* r = rows_.data() + offset_[node] + uint64_t(bucket) * k;
  double s = 0;
  for (uint32_t a = 0; a < k; ++a) s += double(r[a]);
  for (uint32_t a = 0; a < k; ++a) out[a] = s > 0 ? double(r[a]) / s : 1.0 / double(k);
}

}  // namespace gs::mccfr::nlhe
