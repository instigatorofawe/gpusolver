#include "gpusolver/solver_omaha.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>
#include <unordered_map>

// postflop-solver (Rust) never fuses a * b + c; neither do RefSolver / CpuSolver, nor we (pl4.md §2.5).
#pragma clang fp contract(off)

namespace gs {

namespace {

constexpr int kPad = 16;  // floats per 64-byte row unit
int padded(int n) { return (n + kPad - 1) / kPad * kPad; }

[[noreturn]] void bad(const std::string& m) { throw std::invalid_argument("OmahaSolver: " + m); }

// dst[a * dst_stride + i] = row-normalized src over actions: x = clamp ? max(src, 0) : src; x / sum_a x (summed in
// action order), or 1 / k where the sum is +0. detail::normalize_rows's arithmetic, with the denominators in a
// caller row (any hand count).
inline void normalize(const float* __restrict src, size_t src_stride, int k, int n, bool clamp, float* __restrict dst,
                      size_t dst_stride, float* __restrict denom) {
  const float uniform = 1.0f / float(k);
  for (int a = 0; a < k; ++a) {
    const float* __restrict s = src + size_t(a) * src_stride;
    float* __restrict d = dst + size_t(a) * dst_stride;
    for (int i = 0; i < n; ++i) {
      const float x = clamp ? (s[i] > 0.f ? s[i] : 0.f) : s[i];
      d[i] = x;
      denom[i] = a == 0 ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = dst + size_t(a) * dst_stride;
    for (int i = 0; i < n; ++i) d[i] = std::bit_cast<uint32_t>(denom[i]) == 0 ? uniform : d[i] / denom[i];
  }
}

}  // namespace

// Per-participant rows, indexed by depth (pl4.md §3.2). Depths a worker never visits have no rows.
struct OmahaSolver::Worker {
  std::vector<float> buf;
  std::vector<double> dbuf;
  std::vector<size_t> sigma, cfv, creach;  // float offsets per depth (SIZE_MAX: none)
  std::vector<size_t> acc;                 // double offsets per depth
  std::vector<float> denom, root_reach;
  TerminalScratch ts;
  float* sigma_row(int d) { return buf.data() + sigma[size_t(d)]; }
  float* cfv_row(int d) { return buf.data() + cfv[size_t(d)]; }
  float* creach_row(int d) { return buf.data() + creach[size_t(d)]; }
  double* acc_row(int d) { return dbuf.data() + acc[size_t(d)]; }
};

OmahaSolver::OmahaSolver(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands,
                         Variant variant, OmahaSolverOptions opts)
    : tree_(&tree), variant_(variant), opts_(opts), root_board_(std::move(board)), hands_(std::move(hands)) {
  const int K = hole_cards(variant);
  const TreeConfig& cfg = tree.config();
  const int nb0 = int(root_board_.size());
  if (nb0 != 3 + street_index(cfg.initial_street)) bad("board size does not match the tree's initial street");
  CardMask root_mask = 0;
  for (Card c : root_board_) {
    if (c >= kNumCards || (root_mask & card_bit(c))) bad("bad board");
    root_mask |= card_bit(c);
  }
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = hands_[p];
    if (h.k != K) bad("hands must have " + std::to_string(K) + " cards for " + std::string(variant_name(variant)));
    if (h.size() == 0) bad("each player needs at least one hand");
    if (h.cards.size() != h.ids.size() || h.masks.size() != h.ids.size() || h.weights.size() != h.ids.size())
      bad("inconsistent hand set");
    for (int i = 0; i < h.size(); ++i) {
      if (i > 0 && h.ids[size_t(i)] <= h.ids[size_t(i - 1)]) bad("hand ids must ascend");
      if (h.masks[size_t(i)] & root_mask) bad("a hand touches the board");
      if (!(h.weights[size_t(i)] > 0.f) || !std::isfinite(h.weights[size_t(i)])) bad("weights must be finite and > 0");
    }
    stride_[p] = padded(h.size());
  }
  max_hands_ = std::max(hands_[0].size(), hands_[1].size());
  row_ = padded(max_hands_);

  // ---- Boards (TreeLayout's default provider order) ----
  const int s0 = street_index(cfg.initial_street);
  {
    BoardInstance bi;
    for (int i = 0; i < nb0; ++i) bi.cards[size_t(i)] = root_board_[size_t(i)];
    bi.num_cards = uint8_t(nb0);
    boards_[size_t(s0)].push_back(bi);
  }
  for (int s = s0; s + 1 < kNumStreets; ++s) {
    auto& cb = child_begin_[size_t(s)];
    cb.assign(1, 0);
    for (size_t b = 0; b < boards_[size_t(s)].size(); ++b) {
      const BoardInstance& pb = boards_[size_t(s)][b];
      CardMask m = 0;
      for (int i = 0; i < pb.num_cards; ++i) m |= card_bit(pb.cards[size_t(i)]);
      for (int c = 0; c < kNumCards; ++c) {
        if (m & card_bit(Card(c))) continue;
        BoardInstance ch = pb;
        ch.cards[pb.num_cards] = Card(c);
        ch.num_cards = uint8_t(pb.num_cards + 1);
        ch.parent = int32_t(b);
        boards_[size_t(s + 1)].push_back(ch);
      }
      cb.push_back(uint32_t(boards_[size_t(s + 1)].size()));
    }
  }
  // Unique river boards (first appearance), only if the tree has river terminals.
  std::vector<std::array<Card, 5>> unique;
  {
    std::unordered_map<CardMask, int32_t> seen;
    const auto& rb = boards_[size_t(street_index(Street::kRiver))];
    river_unique_.resize(rb.size());
    for (size_t b = 0; b < rb.size(); ++b) {
      CardMask m = 0;
      for (int i = 0; i < 5; ++i) m |= card_bit(rb[b].cards[size_t(i)]);
      auto [it, fresh] = seen.try_emplace(m, int32_t(unique.size()));
      if (fresh) unique.push_back(rb[b].cards);
      river_unique_[b] = it->second;
    }
  }

  // ---- Threads and parallel width ----
  depth_actions_.assign(size_t(tree.max_depth()) + 2, 1);
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind == NodeKind::kDecision)
      depth_actions_[n.depth] = std::max(depth_actions_[n.depth], int(n.num_children));
    if (n.kind == NodeKind::kChance && (first_chance_depth_ < 0 || n.depth < first_chance_depth_))
      first_chance_depth_ = n.depth;
  }
  if (first_chance_depth_ >= 0) par_width_ = kNumCards - nb0;  // children of a first chance node
  int threads = opts_.num_threads > 0 ? opts_.num_threads : default_thread_count();
  threads = std::clamp(threads, 1, par_width_);
  ThreadPoolOptions po;
  po.num_threads = threads;
  po.qos = opts_.qos;
  pool_ = std::make_unique<ThreadPool>(po);

  // ---- Card-removal bins, rank groups, N ----
  subsets_ = std::make_unique<SubsetIndex>(hands_[0], hands_[1]);
  if (tree.count(NodeKind::kShowdown) > 0 || !unique.empty())
    ranks_ = std::make_unique<OmahaRiverRanks>(variant_info(variant).exactly_two, hands_[0], hands_[1],
                                               std::move(unique), pool_.get());
  for (int p = 0; p < 2; ++p) {
    const HandSet& t = hands_[p];
    const HandSet& o = hands_[1 - p];
    const int M = subsets_->per_hand();
    std::vector<double> bins(subsets_->num_bins(), 0.0);
    double total = 0;
    for (int j = 0; j < o.size(); ++j) {
      const double w = o.weights[size_t(j)];
      total += w;
      const uint32_t* id = subsets_->ids(1 - p, j);
      for (int m = 0; m < M; ++m) bins[id[m]] += w;
    }
    compat_[p].assign(size_t(t.size()), 0.0);
    for (int i = 0; i < t.size(); ++i) {
      double acc = total;
      const uint32_t* id = subsets_->ids(p, i);
      for (int m = 0; m < M; ++m) acc += (std::popcount(subsets_->bin_mask(id[m])) & 1 ? -1.0 : 1.0) * bins[id[m]];
      const int32_t sj = subsets_->same_hand(p, i);
      if (sj >= 0) acc += (K & 1 ? -1.0 : 1.0) * double(o.weights[size_t(sj)]);
      compat_[p][size_t(i)] = acc;
    }
  }
  num_combinations_ = 0;
  for (int i = 0; i < hands_[0].size(); ++i)
    num_combinations_ += double(hands_[0].weights[size_t(i)]) * compat_[0][size_t(i)];
  if (!(num_combinations_ > 0)) bad("no valid hand pair");

  // ---- Payoffs (SpotData's formulas) ----
  for (int p = 0; p < 2; ++p) {
    payoff_[p].assign(tree.size(), 0.0);
    for (uint32_t i = 0; i < tree.size(); ++i)
      if (tree.is_terminal(i)) payoff_[p][i] = tree.payoff(i, p) / num_combinations_;
  }
  rake_pay_.assign(tree.size(), 0.0);
  if (cfg.raked()) {
    const double n = num_combinations_;
    for (uint32_t i = 0; i < tree.size(); ++i) {
      if (!tree.is_terminal(i)) continue;
      const TreeNode& t = tree.node(i);
      const int matched = t.kind == NodeKind::kFold ? t.commit[t.player] : t.commit[0];
      const double pot = double(cfg.starting_pot + 2 * matched);
      const double half_pot = 0.5 * pot;
      const double rake = cfg.rake_of(pot);
      const double win = (half_pot - rake) / n, lose = -half_pot / n, tie = -0.5 * rake / n;
      if (t.kind == NodeKind::kFold) {
        for (int p = 0; p < 2; ++p) payoff_[p][i] = p == t.player ? lose : win;
      } else {
        for (int p = 0; p < 2; ++p) payoff_[p][i] = (half_pot - 0.5 * rake) / n;
        rake_pay_[i] = tie;
      }
    }
  }

  // ---- Strategy storage ----
  node_offset_.assign(tree.size(), 0);
  size_t total = 0;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind != NodeKind::kDecision) continue;
    node_offset_[i] = total;
    total += size_t(num_boards(n.street)) * size_t(n.num_children) * size_t(stride_[n.player]);
  }
  regret_.assign(total, 0.f);
  cum_.assign(total, 0.f);
  for (int p = 0; p < 2; ++p) root_cfv_[p].assign(size_t(hands_[p].size()), 0.f);

  make_workers(pool_->num_threads());
}

OmahaSolver::~OmahaSolver() = default;

void OmahaSolver::make_workers(int threads) {
  const size_t row = size_t(row_);
  const size_t depths = depth_actions_.size();
  // Does depth d have a chance node (acc row) / which depths does a worker > 0 visit?
  std::vector<bool> chance_at(depths, false);
  for (uint32_t i = 0; i < tree_->size(); ++i)
    if (tree_->node(i).kind == NodeKind::kChance) chance_at[tree_->node(i).depth] = true;
  const size_t old = workers_.size();
  workers_.resize(size_t(threads));
  for (size_t w = old; w < size_t(threads); ++w) {
    auto wk = std::make_unique<Worker>();
    const int first = w == 0 ? 0 : first_chance_depth_ + 1;
    wk->sigma.assign(depths, SIZE_MAX);
    wk->cfv.assign(depths, SIZE_MAX);
    wk->creach.assign(depths, SIZE_MAX);
    wk->acc.assign(depths, SIZE_MAX);
    size_t f = 0, d64 = 0;
    for (size_t d = size_t(std::max(first, 0)); d < depths; ++d) {
      const size_t k = size_t(depth_actions_[d]);
      wk->sigma[d] = f;
      f += k * row;
      wk->cfv[d] = f;
      f += k * row;
      wk->creach[d] = f;
      f += row;
      if (chance_at[d]) {
        wk->acc[d] = d64;
        d64 += row;
      }
    }
    wk->buf.assign(f, 0.f);
    wk->dbuf.assign(d64, 0.0);
    wk->denom.assign(row, 0.f);
    if (w == 0) wk->root_reach.assign(row, 0.f);
    wk->ts.reserve(subsets_->num_bins(), max_hands_, max_hands_);
    workers_[w] = std::move(wk);
  }
  if (threads > 1 && first_chance_depth_ >= 0 && slots_.empty()) slots_.assign(size_t(par_width_) * row, 0.f);
}

int OmahaSolver::num_threads() const { return pool_->num_threads(); }

void OmahaSolver::set_num_threads(int n) {
  int threads = n > 0 ? n : default_thread_count();
  threads = std::clamp(threads, 1, par_width_);
  if (threads == pool_->num_threads()) return;
  ThreadPoolOptions po;
  po.num_threads = threads;
  po.qos = opts_.qos;
  pool_ = std::make_unique<ThreadPool>(po);
  workers_.resize(std::min(workers_.size(), size_t(threads)));
  make_workers(threads);
}

std::pair<int, int> OmahaSolver::child_boards(Street s, int b) const {
  const auto& cb = child_begin_[size_t(street_index(s))];
  return {int(cb[size_t(b)]), int(cb[size_t(b) + 1])};
}

CardMask OmahaSolver::board_mask(Street s, int b) const {
  const BoardInstance& bi = boards_[size_t(street_index(s))][size_t(b)];
  CardMask m = 0;
  for (int i = 0; i < bi.num_cards; ++i) m |= card_bit(bi.cards[size_t(i)]);
  return m;
}

size_t OmahaSolver::offset(uint32_t node, int board) const {
  const TreeNode& n = tree_->node(node);
  return node_offset_[node] + size_t(board) * size_t(n.num_children) * size_t(stride_[n.player]);
}

std::vector<NodeRef> OmahaSolver::decision_instances() const {
  std::vector<NodeRef> out;
  for (uint32_t i = 0; i < tree_->size(); ++i) {
    const TreeNode& n = tree_->node(i);
    if (n.kind != NodeKind::kDecision) continue;
    for (int b = 0; b < num_boards(n.street); ++b) out.push_back({i, b});
  }
  return out;
}

size_t OmahaSolver::strategy_bytes() const { return (regret_.size() + cum_.size()) * sizeof(float); }

size_t OmahaSolver::memory_bytes() const {
  size_t b = strategy_bytes() + subsets_->memory_bytes() + (ranks_ ? ranks_->memory_bytes() : 0) + slots_.size() * 4;
  for (const auto& w : workers_)
    b += w->buf.size() * 4 + w->dbuf.size() * 8 + w->denom.size() * 4 + w->root_reach.size() * 4 + w->ts.bytes();
  return b;
}

size_t OmahaSolver::estimate_strategy_bytes(const ActionTree& tree, std::array<int, 2> num_hands) {
  const int nb0 = 3 + street_index(tree.config().initial_street);
  std::array<size_t, kNumStreets> boards{};
  size_t n = 1;
  for (int s = street_index(tree.config().initial_street); s < kNumStreets; ++s) {
    boards[size_t(s)] = n;
    n *= size_t(kNumCards - nb0 - (s - street_index(tree.config().initial_street)));
  }
  size_t total = 0;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& nd = tree.node(i);
    if (nd.kind != NodeKind::kDecision) continue;
    total += boards[size_t(street_index(nd.street))] * nd.num_children * size_t(padded(num_hands[nd.player]));
  }
  return 2 * total * sizeof(float);
}

// ---------------------------------------------------------------------------
// Strategies
// ---------------------------------------------------------------------------

const float* OmahaSolver::regret_row(NodeRef at) const { return regret_.data() + offset(at.node, at.board); }
const float* OmahaSolver::cum_row(NodeRef at) const { return cum_.data() + offset(at.node, at.board); }

void OmahaSolver::average_strategy(NodeRef at, float* out) const {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("average_strategy: not a decision node");
  std::vector<float> denom(size_t(num_hands(n.player)));
  normalize(cum_row(at), size_t(stride_[n.player]), n.num_children, num_hands(n.player), false, out,
            size_t(num_hands(n.player)), denom.data());
}

std::vector<float> OmahaSolver::average_strategy(NodeRef at) const {
  const TreeNode& n = tree_->node(at.node);
  std::vector<float> out(size_t(n.num_children) * size_t(num_hands(n.player)));
  average_strategy(at, out.data());
  return out;
}

void OmahaSolver::current_strategy(NodeRef at, float* out) const {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("current_strategy: not a decision node");
  std::vector<float> denom(size_t(num_hands(n.player)));
  normalize(regret_row(at), size_t(stride_[n.player]), n.num_children, num_hands(n.player), true, out,
            size_t(num_hands(n.player)), denom.data());
}

void OmahaSolver::set_average_strategy(NodeRef at, const float* strategy) {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("set_average_strategy: not a decision node");
  float* s = cum_.data() + offset(at.node, at.board);
  const size_t st = size_t(stride_[n.player]);
  const int k = n.num_children, nh = num_hands(n.player);
  const CardMask bm = board_mask(n.street, at.board);
  const auto& masks = hands_[n.player].masks;
  for (int i = 0; i < nh; ++i) {
    const bool blocked = (masks[size_t(i)] & bm) != 0;
    for (int a = 0; a < k; ++a) s[size_t(a) * st + size_t(i)] = blocked ? 1.0f / float(k) : strategy[size_t(a) * nh + i];
  }
}

// ---------------------------------------------------------------------------
// Traversal
// ---------------------------------------------------------------------------

template <OmahaSolver::Mode M>
void OmahaSolver::walk(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top) {
  switch (tree_->node(node).kind) {
    case NodeKind::kDecision:
      decision<M>(node, board, trav, reach, out, w, top);
      return;
    case NodeKind::kChance:
      chance<M>(node, board, trav, reach, out, w, top);
      return;
    case NodeKind::kFold:
    case NodeKind::kShowdown:
      terminal(node, board, trav, reach, out, w);
      return;
  }
}

template <OmahaSolver::Mode M>
void OmahaSolver::decision(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top) {
  const TreeNode& n = tree_->node(node);
  const int k = n.num_children, d = n.depth;
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const auto kids = tree_->children(node);
  const size_t row = size_t(row_);
  float* sigma = w.sigma_row(d);
  float* cfv = w.cfv_row(d);
  const size_t st = size_t(stride_[n.player]);

  if (n.player == trav) {
    for (int a = 0; a < k; ++a) walk<M>(kids[size_t(a)], board, trav, reach, cfv + size_t(a) * row, w, top);
    if constexpr (M == Mode::kBestResponse) {
      std::copy(cfv, cfv + nt, out);
      for (int a = 1; a < k; ++a) {
        const float* __restrict c = cfv + size_t(a) * row;
        for (int i = 0; i < nt; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
      }
      return;
    } else {
      const size_t off = offset(node, board);
      if constexpr (M == Mode::kTrain) normalize(regret_.data() + off, st, k, nt, true, sigma, row, w.denom.data());
      else normalize(cum_.data() + off, st, k, nt, false, sigma, row, w.denom.data());
      for (int a = 0; a < k; ++a) {
        const float* __restrict sg = sigma + size_t(a) * row;
        const float* __restrict c = cfv + size_t(a) * row;
        if (a == 0) {
          for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
        } else {
          for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
        }
      }
      if constexpr (M == Mode::kTrain) {
        float* cum = cum_.data() + off;
        float* reg = regret_.data() + off;
        const float alpha = df_.alpha, beta = df_.beta, gamma = df_.gamma;
        for (int a = 0; a < k; ++a) {
          float* __restrict c = cum + size_t(a) * st;
          float* __restrict r = reg + size_t(a) * st;
          const float* __restrict s = sigma + size_t(a) * row;
          const float* __restrict q = cfv + size_t(a) * row;
          for (int i = 0; i < nt; ++i) {
            c[i] = c[i] * gamma + s[i];
            const float coef = std::signbit(r[i]) ? beta : alpha;
            r[i] = r[i] * coef + q[i];
            r[i] -= out[i];
          }
        }
      }
    }
  } else {
    const size_t off = offset(node, board);
    if constexpr (M == Mode::kTrain) normalize(regret_.data() + off, st, k, no, true, sigma, row, w.denom.data());
    else normalize(cum_.data() + off, st, k, no, false, sigma, row, w.denom.data());
    float* __restrict cr = w.creach_row(d);
    for (int a = 0; a < k; ++a) {
      const float* __restrict s = sigma + size_t(a) * row;
      for (int j = 0; j < no; ++j) cr[j] = s[j] * reach[j];
      if (a == 0) {
        walk<M>(kids[0], board, trav, cr, out, w, top);
      } else {
        float* c = cfv;  // row 0 of this depth's cfv rows: free at an opponent node
        walk<M>(kids[size_t(a)], board, trav, cr, c, w, top);
        for (int i = 0; i < nt; ++i) out[i] += c[i];
      }
    }
  }
}

template <OmahaSolver::Mode M>
void OmahaSolver::chance(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top) {
  const TreeNode& n = tree_->node(node);
  const Street s = n.street;
  const int d = n.depth;
  const uint32_t child = tree_->children(node)[0];
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const int K = hands_[0].k;
  // Cards that can still come given both players' hands: 52 - board - 2K (hold'em: 45 / 44).
  const float scale = 1.0f / float(kNumCards - (3 + street_index(s)) - 2 * K);
  float* __restrict cr = w.creach_row(d);
  for (int j = 0; j < no; ++j) cr[j] = reach[j] * scale;
  double* __restrict acc = w.acc_row(d);
  std::fill(acc, acc + nt, 0.0);
  const auto [b0, b1] = child_boards(s, board);
  const size_t row = size_t(row_);

  if (top && pool_->num_threads() > 1) {
    pool_->parallel_for(size_t(b0), size_t(b1), 1, [&](size_t cb, int wi) {
      walk<M>(child, int(cb), trav, cr, slots_.data() + (cb - size_t(b0)) * row, *workers_[size_t(wi)], false);
    });
    for (int cb = b0; cb < b1; ++cb) {
      const float* v = slots_.data() + size_t(cb - b0) * row;
      for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
    }
  } else {
    float* v = w.cfv_row(d);
    for (int cb = b0; cb < b1; ++cb) {
      walk<M>(child, cb, trav, cr, v, w, false);
      for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
    }
  }
  for (int i = 0; i < nt; ++i) out[i] = float(acc[i]);
}

void OmahaSolver::terminal(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w) {
  const TreeNode& n = tree_->node(node);
  if (n.kind == NodeKind::kShowdown) {
    k_showdown(*subsets_, *ranks_, trav, river_unique_[size_t(board)], reach, payoff_[trav][node], rake_pay_[node],
               out, w.ts);
  } else {
    k_fold(*subsets_, hands_[trav], hands_[1 - trav], trav, board_mask(n.street, board), reach, payoff_[trav][node],
           out, w.ts);
  }
}

void OmahaSolver::run(Mode m, int trav) {
  Worker& w = *workers_[0];
  const HandSet& o = hands_[1 - trav];
  std::copy(o.weights.begin(), o.weights.end(), w.root_reach.begin());
  float* out = root_cfv_[trav].data();
  switch (m) {
    case Mode::kTrain:
      walk<Mode::kTrain>(0, 0, trav, w.root_reach.data(), out, w, true);
      break;
    case Mode::kAverage:
      walk<Mode::kAverage>(0, 0, trav, w.root_reach.data(), out, w, true);
      break;
    case Mode::kBestResponse:
      walk<Mode::kBestResponse>(0, 0, trav, w.root_reach.data(), out, w, true);
      break;
  }
}

// ---------------------------------------------------------------------------
// Public driving / evaluation
// ---------------------------------------------------------------------------

void OmahaSolver::iterate(int n) {
  for (int k = 0; k < n; ++k) {
    df_ = discount_factors(opts_.dcfr, iteration_);
    for (int p = 0; p < 2; ++p) run(Mode::kTrain, p);
    ++iteration_;
  }
}

std::array<double, 2> OmahaSolver::best_response_values() {
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    run(Mode::kBestResponse, p);
    for (int i = 0; i < num_hands(p); ++i)
      br[p] += double(hands_[p].weights[size_t(i)]) * double(root_cfv_[p][size_t(i)]);
  }
  return br;
}

std::array<double, 2> OmahaSolver::current_values() {
  std::array<double, 2> ev{};
  for (int p = 0; p < 2; ++p) {
    run(Mode::kAverage, p);
    for (int i = 0; i < num_hands(p); ++i)
      ev[p] += double(hands_[p].weights[size_t(i)]) * double(root_cfv_[p][size_t(i)]);
  }
  return ev;
}

double OmahaSolver::exploitability() {
  const auto br = best_response_values();
  if (!tree_->config().raked()) return 0.5 * (br[0] + br[1]);
  const auto cur = current_values();
  return 0.5 * ((br[0] - cur[0]) + (br[1] - cur[1]));
}

double OmahaSolver::exploitability_pct() { return 100.0 * exploitability() / tree_->config().starting_pot; }

OmahaRootValues OmahaSolver::root_values() {
  OmahaRootValues rv;
  const double half_pot = 0.5 * tree_->config().starting_pot;
  for (int p = 0; p < 2; ++p) {
    run(Mode::kAverage, p);
    const int n = num_hands(p);
    rv.ev[p].resize(size_t(n));
    double num = 0, den = 0;
    for (int i = 0; i < n; ++i) {
      const double w = compat_[p][size_t(i)];
      const double ev = w > 0 ? double(root_cfv_[p][size_t(i)]) * num_combinations_ / w + half_pot : 0.0;
      rv.ev[p][size_t(i)] = float(ev);
      const double nw = double(hands_[p].weights[size_t(i)]) * w;
      num += ev * nw;
      den += nw;
    }
    rv.game_value[p] = den > 0 ? num / den : 0.0;
  }
  return rv;
}

}  // namespace gs
