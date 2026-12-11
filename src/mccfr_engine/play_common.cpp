// Shared pieces of MC12b's evaluators: see play_common.hpp and docs/design/mc12b.md.
#include "mccfr_engine/play_common.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"

namespace gs::mccfr::nlhe::play {

namespace {
constexpr int K = 169;
}

int action_code(const PreflopGame& g, uint32_t node, int a) {
  if (node < g.preflop_nodes()) {
    switch (g.rules_tree().edges(int32_t(node))[size_t(a)].kind) {
      case rules::ActKind::kFold: return 0;
      case rules::ActKind::kCheck: return 1;
      case rules::ActKind::kCall: return 2;
      default: return 3;
    }
  }
  const auto [r, tn] = g.blueprint()->locate(node);
  const spot::MultiwayTree& t = g.blueprint()->mw_tree_of(r);
  switch (t.node(t.children(tn)[size_t(a)]).action.kind) {
    case ActionKind::kFold: return 0;
    case ActionKind::kCheck: return 1;
    case ActionKind::kCall: return 2;
    default: return 3;
  }
}

TreeInfo::TreeInfo(const PreflopGame& g) {
  const PublicTree& pt = g.tree();
  const size_t n = pt.size();
  passive.assign(n, -1);
  fold.assign(n, -1);
  code.assign(n, -1);
  cc_term.assign(n, UINT32_MAX);
  for (uint32_t i = 0; i < n; ++i) {
    const PublicNode& pn = pt.node(i);
    if (pn.kind != NodeKind::kDecision) continue;
    int check = -1, call = -1, other = -1, f = -1;
    for (uint32_t a = 0; a < pn.num_children; ++a) {
      const int c = action_code(g, i, int(a));
      code[pt.child(i, a)] = int8_t(c);
      switch (c) {
        case 0: f = f < 0 ? int(a) : f; break;
        case 1: check = check < 0 ? int(a) : check; break;
        case 2: call = call < 0 ? int(a) : call; break;
        default: other = other < 0 ? int(a) : other; break;
      }
    }
    passive[i] = int8_t(check >= 0 ? check : call >= 0 ? call : other >= 0 ? other : 0);
    fold[i] = int8_t(f);
  }
  // The passive line's terminal, memoized along each walk.
  std::vector<uint32_t> path;
  for (uint32_t i = 0; i < n; ++i) {
    if (cc_term[i] != UINT32_MAX) continue;
    path.clear();
    uint32_t x = i;
    while (cc_term[x] == UINT32_MAX && pt.node(x).kind != NodeKind::kTerminal) {
      path.push_back(x);
      x = pt.node(x).kind == NodeKind::kChance ? pt.child(x, 0) : pt.child(x, uint32_t(passive[x]));
    }
    const uint32_t t = pt.node(x).kind == NodeKind::kTerminal ? x : cc_term[x];
    cc_term[x] = t;
    for (uint32_t y : path) cc_term[y] = t;
  }
}

void policy_row(const PreflopGame& g, const Policy& pol, uint32_t node, uint32_t cls, double* out) {
  if (node >= g.preflop_nodes()) {
    pol.postflop->row(node, cls, out);
    return;
  }
  const rules::PreflopTree& t = g.rules_tree();
  const rules::Node& nd = t.node(int32_t(node));
  const double* row = pol.preflop.data() + size_t(K) * size_t(t.action_offset(nd.decision)) + size_t(cls) * nd.num_edges;
  std::copy(row, row + nd.num_edges, out);
}

int sample_row(const double* p, int k, RngStream& rng) {
  double z = 0;
  for (int a = 0; a < k; ++a) z += std::max(0.0, p[a]);
  if (!(z > 0)) return int(rng.below(uint32_t(k)));
  double x = rng.uniform() * z;
  int last = 0;
  for (int a = 0; a < k; ++a) {
    if (!(p[a] > 0)) continue;
    last = a;
    x -= p[a];
    if (x < 0) return a;
  }
  return last;
}

void check_policy(const PreflopGame& g, const Policy& pol) {
  const size_t want = size_t(K) * size_t(g.rules_tree().counts().actions);
  if (pol.preflop.size() != want)
    throw std::invalid_argument("the profile has " + std::to_string(pol.preflop.size()) + " entries, the tree needs " +
                                std::to_string(want));
  if (g.has_postflop() && !pol.postflop) throw std::invalid_argument("a blueprint needs its postflop strategy");
}

// ---- Completions

namespace {
CardMask holes_mask(const PreflopGame& g, const Deal& d) {
  CardMask m = 0;
  for (int s = 0; s < g.num_players(); ++s) m |= d.hole[size_t(s)].mask();
  return m;
}
}  // namespace

void Completions::rank_all(const PreflopGame& g, const Deal& d, uint32_t seats) {
  seats_ = seats;
  ranks_.resize(boards_.size());
  for (size_t j = 0; j < boards_.size(); ++j) {
    const BoardEval be(std::span<const Card>(boards_[j].data(), 5));
    for (int s = 0; s < g.num_players(); ++s)
      if ((seats >> s) & 1) ranks_[j][size_t(s)] = be.rank(d.hole[size_t(s)]);
  }
  cache_.clear();
}

void Completions::enumerate(const PreflopGame& g, const Deal& d, int nb, uint32_t seats) {
  known_ = nb;
  boards_.clear();
  CardMask used = holes_mask(g, d);
  std::array<Card, 5> b{};
  for (int i = 0; i < nb; ++i) {
    b[size_t(i)] = d.board[size_t(i)];
    used |= card_bit(d.board[size_t(i)]);
  }
  std::array<Card, kNumCards> rest;
  int nr = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!(used & card_bit(Card(c)))) rest[size_t(nr++)] = Card(c);
  if (nb == 5) {
    boards_.push_back(b);
  } else if (nb == 4) {
    for (int x = 0; x < nr; ++x) {
      b[4] = rest[size_t(x)];
      boards_.push_back(b);
    }
  } else {
    for (int x = 0; x < nr; ++x)
      for (int y = x + 1; y < nr; ++y) {
        b[3] = rest[size_t(x)];
        b[4] = rest[size_t(y)];
        boards_.push_back(b);
      }
  }
  rank_all(g, d, seats);
}

void Completions::sample(const PreflopGame& g, const Deal& d, int m, RngStream& rng, uint32_t seats) {
  known_ = 0;
  boards_.resize(size_t(m));
  const CardMask used = holes_mask(g, d);
  std::array<Card, kNumCards> rest;
  int nr = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!(used & card_bit(Card(c)))) rest[size_t(nr++)] = Card(c);
  for (int j = 0; j < m; ++j) {
    for (int i = 0; i < 5; ++i) {  // a partial Fisher-Yates shuffle: five distinct cards, uniformly
      const int k = i + int(rng.below(uint32_t(nr - i)));
      std::swap(rest[size_t(i)], rest[size_t(k)]);
      boards_[size_t(j)][size_t(i)] = rest[size_t(i)];
    }
  }
  rank_all(g, d, seats);
}

Completions::Groups& Completions::groups(const PreflopGame& g, uint32_t live, const Deal& d) {
  for (Groups& x : cache_)
    if (x.live == live) return x;
  // Key: for each live seat s, the number of live seats ranked strictly above it (4 bits per seat). Two boards
  // with the same key order the live seats the same way, ties included.
  scratch_.resize(boards_.size());
  const int n = g.num_players();
  for (size_t j = 0; j < boards_.size(); ++j) {
    uint64_t key = 0;
    for (int s = 0; s < n; ++s) {
      if (!((live >> s) & 1)) continue;
      uint64_t above = 0;
      for (int t = 0; t < n; ++t)
        if (((live >> t) & 1) && ranks_[j][size_t(t)] > ranks_[j][size_t(s)]) ++above;
      key |= above << (4 * s);
    }
    scratch_[j] = {key, uint32_t(j)};
  }
  std::sort(scratch_.begin(), scratch_.end());
  Groups gr;
  gr.live = live;
  for (size_t j = 0; j < scratch_.size();) {
    size_t e = j;
    while (e < scratch_.size() && scratch_[e].first == scratch_[j].first) ++e;
    Group x;
    x.key = scratch_[j].first;
    x.count = uint32_t(e - j);
    x.rep = d;
    const uint32_t b = scratch_[j].second;
    x.rep.board = boards_[b];
    x.rep.board_ready = false;
    x.rep.bucketed = 0;
    x.rep.ranked = 0;
    for (int s = 0; s < n; ++s)
      if ((seats_ >> s) & 1) {
        x.rep.rank[size_t(s)] = ranks_[b][size_t(s)];
        x.rep.ranked |= 1u << s;
      }
    gr.g.push_back(x);
    j = e;
  }
  cache_.push_back(std::move(gr));
  return cache_.back();
}

double Completions::value(const PreflopGame& g, uint32_t term, int seat, const Deal& d) {
  const PublicNode& pn = g.tree().node(term);
  const uint32_t all = (1u << g.num_players()) - 1;
  const uint32_t live = all & ~pn.exited & seats_;
  Groups& gr = groups(g, live, d);
  double sum = 0;
  for (Group& x : gr.g) sum += double(x.count) * g.utility(term, seat, x.rep);
  return sum / double(boards_.size());
}

}  // namespace gs::mccfr::nlhe::play
