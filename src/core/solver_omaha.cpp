#include "gpusolver/solver_omaha.hpp"

#include "omaha_normalize.hpp"
#include "solver_omaha_offload.hpp"  // PL4g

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

using omaha_detail::normalize;  // omaha_normalize.hpp (shared with the batched river pass)

// Workspace shape of a tree (pl4.md §3.2, §11.4): max children of a decision at each depth (1 elsewhere), the
// depths holding chance nodes, the first chance depth (-1: a river root) and the parallel width.
struct Shape {
  std::vector<int> depth_actions;
  std::vector<bool> chance_at;
  int first_chance_depth = -1;
  int par_width = 1;
};

Shape tree_shape(const ActionTree& tree) {
  Shape s;
  s.depth_actions.assign(size_t(tree.max_depth()) + 2, 1);
  s.chance_at.assign(s.depth_actions.size(), false);
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind == NodeKind::kDecision)
      s.depth_actions[n.depth] = std::max(s.depth_actions[n.depth], int(n.num_children));
    if (n.kind == NodeKind::kChance) {
      s.chance_at[n.depth] = true;
      if (s.first_chance_depth < 0 || n.depth < s.first_chance_depth) s.first_chance_depth = n.depth;
    }
  }
  const int nb0 = 3 + street_index(tree.config().initial_street);
  s.par_width = s.first_chance_depth >= 0 ? kNumCards - nb0 : OmahaSolver::kRiverMaxThreads;
  return s;
}

int clamp_threads(int requested, const Shape& s) {
  const int t = requested > 0 ? requested : default_thread_count();
  return std::clamp(t, 1, s.par_width);
}

// First depth with rows for worker w: participant 0 walks from the root; the others run chance children
// (below the first chance depth) or, at a river root, only terminals of the river pass (no rows).
size_t first_row_depth(const Shape& s, size_t w) {
  if (w == 0) return 0;
  return s.first_chance_depth >= 0 ? size_t(s.first_chance_depth + 1) : s.depth_actions.size();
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
  if (!opts_.store_rivers && !opts_.browse_only) bad("store_rivers = false needs browse_only");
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
  {
    const Shape sh = tree_shape(tree);
    depth_actions_ = sh.depth_actions;
    first_chance_depth_ = sh.first_chance_depth;
    par_width_ = sh.par_width;  // children of a first chance node; a river root: the river pass's cap
  }
  if (first_chance_depth_ < 0) rp_ = make_river_plan(tree);
  const int threads = opts_.browse_only ? 1 : clamp_threads(opts_.num_threads, tree_shape(tree));
  ThreadPoolOptions po;
  po.num_threads = threads;
  po.qos = opts_.qos;
  pool_ = std::make_unique<ThreadPool>(po);

  // ---- Card-removal bins, rank groups, N ----
  subsets_ = std::make_unique<SubsetIndex>(hands_[0], hands_[1]);
  if (tree.count(NodeKind::kShowdown) > 0 && !opts_.browse_only)  // PL5: a browse-only solver never traverses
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
    if (!opts_.store_rivers && n.street == Street::kRiver) {  // PL5: a No rivers file's solver
      node_offset_[i] = SIZE_MAX;
      continue;
    }
    node_offset_[i] = total;
    total += size_t(num_boards(n.street)) * size_t(n.num_children) * size_t(stride_[n.player]);
  }
  if (!opts_.browse_only) regret_.assign(total, 0.f);
  cum_.assign(total, 0.f);
  for (int p = 0; p < 2; ++p) root_cfv_[p].assign(size_t(hands_[p].size()), 0.f);

  if (opts_.terminals && !opts_.browse_only) make_offload();  // PL4g: river and turn roots (before the workers)
  if (!opts_.browse_only) make_workers(pool_->num_threads());
}

OmahaSolver::~OmahaSolver() = default;

void OmahaSolver::make_workers(int threads) {
  const size_t row = size_t(row_);
  const size_t depths = depth_actions_.size();
  // Does depth d have a chance node (acc row) / which depths does a worker > 0 visit?
  const Shape sh = tree_shape(*tree_);
  const std::vector<bool>& chance_at = sh.chance_at;
  const size_t old = workers_.size();
  workers_.resize(size_t(threads));
  for (size_t w = old; w < size_t(threads); ++w) {
    auto wk = std::make_unique<Worker>();
    wk->sigma.assign(depths, SIZE_MAX);
    wk->cfv.assign(depths, SIZE_MAX);
    wk->creach.assign(depths, SIZE_MAX);
    wk->acc.assign(depths, SIZE_MAX);
    size_t f = 0, d64 = 0;
    for (size_t d = first_row_depth(sh, w); d < depths; ++d) {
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
  // PL4g: with a terminal backend, the batched pass (pl4g.md §3.2) replaces the parallel chance node's slots and the
  // river pass, so neither is allocated.
  if (threads > 1 && first_chance_depth_ >= 0 && slots_.empty() && !offload_)
    slots_.assign(size_t(par_width_) * row, 0.f);
  // The river pass's rows (pl4.md §11.4): only while it runs (a river root with more than one thread).
  if (first_chance_depth_ < 0) {
    if (threads > 1 && rp_buf_.empty() && !offload_) rp_buf_.assign(rp_.rows() * row, 0.f);
    if (threads == 1) std::vector<float>().swap(rp_buf_);
  }
}

OmahaSolver::RiverPlan OmahaSolver::make_river_plan(const ActionTree& tree) {
  RiverPlan rp;
  // Pre-order (children in action order).
  std::vector<uint32_t> stack{0};
  while (!stack.empty()) {
    const uint32_t n = stack.back();
    stack.pop_back();
    rp.order.push_back(n);
    const auto kids = tree.children(n);
    for (size_t a = kids.size(); a-- > 0;) stack.push_back(kids[a]);
  }
  rp.out.assign(tree.size(), -1);
  for (size_t i = 1; i < rp.order.size(); ++i) rp.out[rp.order[i]] = int32_t(i - 1);
  rp.out_rows = int(rp.order.size()) - 1;
  for (int trav = 0; trav < 2; ++trav) {
    auto& r = rp.reach[size_t(trav)];
    r.assign(tree.size(), -1);
    r[0] = 0;
    int next = 1;
    for (uint32_t n : rp.order) {
      const TreeNode& nd = tree.node(n);
      if (nd.kind != NodeKind::kDecision) continue;
      const auto kids = tree.children(n);
      rp.max_k = std::max(rp.max_k, int(nd.num_children));
      for (size_t a = 0; a < kids.size(); ++a)
        r[kids[a]] = nd.player == trav ? r[n] : next + int(a);  // consecutive
      if (nd.player != trav) next += int(kids.size());
    }
    rp.reach_rows = std::max(rp.reach_rows, next);
  }
  for (NodeKind kind : {NodeKind::kShowdown, NodeKind::kFold})
    for (uint32_t n : rp.order)
      if (tree.node(n).kind == kind) rp.terminals.push_back(n);
  return rp;
}

bool OmahaSolver::river_pass() const { return first_chance_depth_ < 0 && pool_->num_threads() > 1; }

int OmahaSolver::num_threads() const { return pool_->num_threads(); }

double OmahaSolver::joint_reach_mass(const std::vector<float>& r0, const std::vector<float>& r1) const {
  if (int(r0.size()) != hands_[0].size() || int(r1.size()) != hands_[1].size())
    throw std::invalid_argument("OmahaSolver::joint_reach_mass: reach size");
  // sum over S of (-1)^|S| A0(S) A1(S), A_p(S) = the reach of p's hands containing S: S empty (the totals), the
  // proper subsets (the bins), the whole hand (the same hand in both sets).
  const int M = subsets_->per_hand(), K = hands_[0].k;
  std::vector<double> bins(subsets_->num_bins(), 0.0);
  double total1 = 0;
  for (int j = 0; j < hands_[1].size(); ++j) {
    const double w = r1[size_t(j)];
    if (w == 0) continue;
    total1 += w;
    const uint32_t* id = subsets_->ids(1, j);
    for (int m = 0; m < M; ++m) bins[id[m]] += w;
  }
  double mass = 0;
  for (int i = 0; i < hands_[0].size(); ++i) {
    const double w = r0[size_t(i)];
    if (w == 0) continue;
    double acc = total1;
    const uint32_t* id = subsets_->ids(0, i);
    for (int m = 0; m < M; ++m) acc += (std::popcount(subsets_->bin_mask(id[m])) & 1 ? -1.0 : 1.0) * bins[id[m]];
    const int32_t sj = subsets_->same_hand(0, i);
    if (sj >= 0) acc += (K & 1 ? -1.0 : 1.0) * double(r1[size_t(sj)]);
    mass += w * acc;
  }
  return mass > 0 ? mass : 0;
}

void OmahaSolver::set_num_threads(int n) {
  if (opts_.browse_only) return;  // PL5: one thread, no workspaces
  int threads = n > 0 ? n : default_thread_count();
  threads = std::clamp(threads, 1, par_width_);
  if (threads == pool_->num_threads()) return;
  ThreadPoolOptions po;
  po.num_threads = threads;
  po.qos = opts_.qos;
  pool_ = std::make_unique<ThreadPool>(po);
  workers_.resize(std::min(workers_.size(), size_t(threads)));
  make_workers(threads);
  if (offload_) offload_->set_pool(pool_.get());  // PL4g: the backend runs on the new pool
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

OmahaMemory OmahaSolver::memory() const {
  OmahaMemory m;
  m.strategies = strategy_bytes();
  m.workspace = slots_.size() * 4;
  for (const auto& w : workers_) {
    m.workspace += w->buf.size() * 4 + w->dbuf.size() * 8 + w->denom.size() * 4 + w->root_reach.size() * 4;
    m.scratch += w->ts.bytes();
  }
  m.river_pass = rp_buf_.size() * 4;
  m.subsets = subsets_->memory_bytes();
  m.ranks = ranks_ ? ranks_->memory_bytes() : 0;
  m.offload = offload_bytes();
  return m;
}

size_t OmahaSolver::memory_bytes() const { return memory().total(); }

OmahaMemory OmahaSolver::memory_at_threads(int threads) const {
  if (offload_)  // PL4g
    return estimate_offload_memory(*tree_, {hands_[0].size(), hands_[1].size()}, hole_cards(variant_),
                                   threads > 0 ? threads : default_thread_count(), subsets_->num_bins(),
                                   opts_.offload_boards);
  return estimate_memory(*tree_, {hands_[0].size(), hands_[1].size()}, hole_cards(variant_),
                         threads > 0 ? threads : default_thread_count(), subsets_->num_bins());
}

OmahaMemory OmahaSolver::estimate_memory(const ActionTree& tree, std::array<int, 2> num_hands, int k,
                                         int threads, uint32_t num_bins) {
  if (k < 2 || k > 6) throw std::invalid_argument("OmahaSolver::estimate_memory: k must be 2..6");
  OmahaMemory m;
  m.strategies = estimate_strategy_bytes(tree, num_hands);
  const Shape sh = tree_shape(tree);
  const int t = clamp_threads(threads, sh);
  const int max_hands = std::max(num_hands[0], num_hands[1]);
  const size_t row = size_t(padded(max_hands));
  const size_t depths = sh.depth_actions.size();
  const int nb0 = 3 + street_index(tree.config().initial_street);
  // Subset bins: the built solver numbers the subsets that occur, at most every subset of the live cards.
  const int M = (1 << k) - 2;
  uint64_t all_subsets = 0;
  for (int s = 1; s < k; ++s) {
    uint64_t c = 1;  // C(52 - nb0, s)
    for (int i = 0; i < s; ++i) c = c * uint64_t(kNumCards - nb0 - i) / uint64_t(i + 1);
    all_subsets += c;
  }
  const uint64_t bins =
      num_bins > 0 ? num_bins
                   : 1 + std::min<uint64_t>(all_subsets, uint64_t(M) * uint64_t(num_hands[0] + num_hands[1]));
  for (int w = 0; w < t; ++w) {
    size_t f = 0, d64 = 0;
    for (size_t d = first_row_depth(sh, size_t(w)); d < depths; ++d) {
      f += (2 * size_t(sh.depth_actions[d]) + 1) * row;
      if (sh.chance_at[d]) d64 += row;
    }
    // Rows, accumulators, denominator, root reach.
    m.workspace += f * 4 + d64 * 8 + row * 4 + (w == 0 ? row * 4 : 0);
    m.scratch += size_t(bins) * 16 + size_t(max_hands) * (16 + 8);  // TerminalScratch::reserve
  }
  if (t > 1 && sh.first_chance_depth >= 0) m.workspace += size_t(sh.par_width) * row * 4;
  if (t > 1 && sh.first_chance_depth < 0) m.river_pass = make_river_plan(tree).rows() * row * 4;
  const size_t hands = size_t(num_hands[0]) + size_t(num_hands[1]);
  m.subsets = hands * size_t(M) * 4 + hands * 4 + size_t(bins) * 8;
  if (tree.count(NodeKind::kShowdown) > 0) {
    uint64_t rivers = 1;  // unique 5-card river boards: C(52 - nb0, 5 - nb0)
    for (int i = 0; i < 5 - nb0; ++i) rivers = rivers * uint64_t(kNumCards - nb0 - i) / uint64_t(i + 1);
    m.ranks = size_t(rivers) * (hands + 256 * 2 + 2 + 8 + 5);
  }
  return m;
}

OmahaMemory OmahaSolver::estimate_offload_memory(const ActionTree& tree, std::array<int, 2> num_hands, int k,
                                                 int threads, uint32_t num_bins, int offload_boards) {
  OmahaMemory m = estimate_memory(tree, num_hands, k, threads, num_bins);
  const Street s0 = tree.config().initial_street;
  if (s0 != Street::kRiver && s0 != Street::kTurn) return m;  // flop roots ignore the backend
  const Shape sh = tree_shape(tree);
  const int t = clamp_threads(threads, sh);
  const size_t row = size_t(padded(std::max(num_hands[0], num_hands[1])));
  if (t > 1 && sh.first_chance_depth >= 0) m.workspace -= size_t(sh.par_width) * row * 4;  // no chance slots
  m.river_pass = 0;
  std::vector<OffloadPlan> plans;
  std::vector<int32_t> plan_of;
  make_offload_plans(tree, plans, plan_of);
  const OffloadRows r = offload_rows(plans, s0 == Street::kRiver, row, offload_boards);
  m.offload = (r.reach + r.out + r.dec + r.sigma + r.denom) * sizeof(float) + r.tasks * sizeof(OmahaTerminalTask);
  return m;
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

size_t OmahaSolver::estimate_browse_bytes(const ActionTree& tree, std::array<int, 2> num_hands, int k,
                                          bool store_rivers) {
  if (k < 2 || k > 6) throw std::invalid_argument("OmahaSolver::estimate_browse_bytes: k must be 2..6");
  const int s0 = street_index(tree.config().initial_street);
  const int nb0 = 3 + s0;
  std::array<size_t, kNumStreets> boards{};
  size_t n = 1;
  for (int s = s0; s < kNumStreets; ++s) {
    boards[size_t(s)] = n;
    n *= size_t(kNumCards - nb0 - (s - s0));
  }
  size_t cum = 0;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& nd = tree.node(i);
    if (nd.kind != NodeKind::kDecision || (!store_rivers && nd.street == Street::kRiver)) continue;
    cum += boards[size_t(street_index(nd.street))] * nd.num_children * size_t(padded(num_hands[nd.player]));
  }
  // The subset index as estimate_memory bounds it (the constructor needs it for num_combinations()).
  const int M = (1 << k) - 2;
  uint64_t all_subsets = 0;
  for (int s = 1; s < k; ++s) {
    uint64_t c = 1;
    for (int i = 0; i < s; ++i) c = c * uint64_t(kNumCards - nb0 - i) / uint64_t(i + 1);
    all_subsets += c;
  }
  const size_t hands = size_t(num_hands[0]) + size_t(num_hands[1]);
  const uint64_t bins = 1 + std::min<uint64_t>(all_subsets, uint64_t(M) * hands);
  return cum * sizeof(float) + hands * size_t(M) * 4 + hands * 4 + size_t(bins) * 8;
}

// ---------------------------------------------------------------------------
// Strategies
// ---------------------------------------------------------------------------

bool OmahaSolver::stores(uint32_t node) const {
  return node < node_offset_.size() && tree_->node(node).kind == NodeKind::kDecision && node_offset_[node] != SIZE_MAX;
}

namespace {
void require_rows(bool stored, bool regrets) {
  if (!stored) throw std::logic_error("OmahaSolver: this node's strategy is not stored (a solver without river rows)");
  if (!regrets) throw std::logic_error("OmahaSolver: a browse-only solver has no regrets");
}
}  // namespace

const float* OmahaSolver::regret_row(NodeRef at) const {
  require_rows(stores(at.node), !opts_.browse_only);
  return regret_.data() + offset(at.node, at.board);
}
const float* OmahaSolver::cum_row(NodeRef at) const {
  require_rows(stores(at.node), true);
  return cum_.data() + offset(at.node, at.board);
}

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
  require_rows(stores(at.node), true);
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

  if (top && offload_) {
    offload_chance<M>(node, board, trav, cr, acc);  // PL4g: the batched river pass
  } else if (top && pool_->num_threads() > 1) {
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
  if (offload_) return offload_terminal(node, board, trav, reach, out);  // PL4g: turn-street folds
  const TreeNode& n = tree_->node(node);
  if (n.kind == NodeKind::kShowdown) {
    k_showdown(*subsets_, *ranks_, trav, river_unique_[size_t(board)], reach, payoff_[trav][node], rake_pay_[node],
               out, w.ts);
  } else {
    k_fold(*subsets_, hands_[trav], hands_[1 - trav], trav, board_mask(n.street, board), reach, payoff_[trav][node],
           out, w.ts);
  }
}

// The level-synchronous river pass (pl4.md §11.4): the depth-first walk's per-node arithmetic in three
// phases, so every value is bitwise the walk's. Buffers indexed by hand are shared across tiles: tiles
// partition the hands.
template <OmahaSolver::Mode M>
void OmahaSolver::run_river_pass(int trav) {
  constexpr int kTile = 2048;
  const size_t row = size_t(row_);
  float* reach_rows = rp_buf_.data();
  float* out_rows = reach_rows + size_t(rp_.reach_rows) * row;
  float* sigma = out_rows + size_t(rp_.out_rows) * row;
  float* denom = sigma + size_t(rp_.max_k) * row;
  const std::vector<int32_t>& rslot = rp_.reach[size_t(trav)];
  auto reach_of = [&](uint32_t n) { return reach_rows + size_t(rslot[n]) * row; };
  auto out_of = [&](uint32_t n) {
    return rp_.out[n] < 0 ? root_cfv_[trav].data() : out_rows + size_t(rp_.out[n]) * row;
  };
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const HandSet& o = hands_[1 - trav];
  std::copy(o.weights.begin(), o.weights.end(), reach_of(0));

  // 1. Opponent reach, top-down: each opponent decision's strategy into its children's (consecutive) reach
  // rows, then times its own reach (the walk's cr[j] = s[j] * reach[j]).
  pool_->parallel_for(0, size_t((no + kTile - 1) / kTile), 1, [&](size_t t, int) {
    const int j0 = int(t) * kTile, n = std::min(kTile, no - j0);
    for (uint32_t node : rp_.order) {
      const TreeNode& nd = tree_->node(node);
      if (nd.kind != NodeKind::kDecision || nd.player == trav) continue;
      const int k = nd.num_children;
      const size_t st = size_t(stride_[nd.player]);
      const size_t off = offset(node, 0) + size_t(j0);
      float* dst = reach_of(tree_->children(node)[0]);
      if constexpr (M == Mode::kTrain)
        normalize(regret_.data() + off, st, k, n, true, dst + j0, row, denom + j0);
      else
        normalize(cum_.data() + off, st, k, n, false, dst + j0, row, denom + j0);
      const float* __restrict r = reach_of(node);
      for (int a = 0; a < k; ++a) {
        float* __restrict c = dst + size_t(a) * row;
        for (int j = j0; j < j0 + n; ++j) c[j] = c[j] * r[j];
      }
    }
  });
  // 2. Terminals, one per task (showdowns first).
  pool_->parallel_for(0, rp_.terminals.size(), 1, [&](size_t t, int wi) {
    const uint32_t node = rp_.terminals[t];
    terminal(node, 0, trav, reach_of(node), out_of(node), *workers_[size_t(wi)]);
  });
  // 3. Values bottom-up (reverse pre-order: children first), with the traverser's updates.
  pool_->parallel_for(0, size_t((nt + kTile - 1) / kTile), 1, [&](size_t t, int) {
    const int i0 = int(t) * kTile, i1 = std::min(nt, i0 + kTile);
    for (auto it = rp_.order.rbegin(); it != rp_.order.rend(); ++it) {
      const uint32_t node = *it;
      const TreeNode& nd = tree_->node(node);
      if (nd.kind != NodeKind::kDecision) continue;
      const int k = nd.num_children;
      const auto kids = tree_->children(node);
      float* __restrict out = out_of(node);
      if (nd.player != trav) {
        const float* __restrict c0 = out_of(kids[0]);
        for (int i = i0; i < i1; ++i) out[i] = c0[i];
        for (int a = 1; a < k; ++a) {
          const float* __restrict c = out_of(kids[size_t(a)]);
          for (int i = i0; i < i1; ++i) out[i] += c[i];
        }
        continue;
      }
      if constexpr (M == Mode::kBestResponse) {
        const float* __restrict c0 = out_of(kids[0]);
        for (int i = i0; i < i1; ++i) out[i] = c0[i];
        for (int a = 1; a < k; ++a) {
          const float* __restrict c = out_of(kids[size_t(a)]);
          for (int i = i0; i < i1; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
        }
      } else {
        const size_t st = size_t(stride_[nd.player]);
        const size_t off = offset(node, 0);
        if constexpr (M == Mode::kTrain)
          normalize(regret_.data() + off + size_t(i0), st, k, i1 - i0, true, sigma + i0, row, denom + i0);
        else
          normalize(cum_.data() + off + size_t(i0), st, k, i1 - i0, false, sigma + i0, row, denom + i0);
        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * row;
          const float* __restrict c = out_of(kids[size_t(a)]);
          if (a == 0) {
            for (int i = i0; i < i1; ++i) out[i] = sg[i] * c[i];
          } else {
            for (int i = i0; i < i1; ++i) out[i] += sg[i] * c[i];
          }
        }
        if constexpr (M == Mode::kTrain) {
          float* cum = cum_.data() + off;
          float* reg = regret_.data() + off;
          const float alpha = df_.alpha, beta = df_.beta, gamma = df_.gamma;
          for (int a = 0; a < k; ++a) {
            float* __restrict c = cum + size_t(a) * st;
            float* __restrict r = reg + size_t(a) * st;
            const float* __restrict sg = sigma + size_t(a) * row;
            const float* __restrict q = out_of(kids[size_t(a)]);
            for (int i = i0; i < i1; ++i) {
              c[i] = c[i] * gamma + sg[i];
              const float coef = std::signbit(r[i]) ? beta : alpha;
              r[i] = r[i] * coef + q[i];
              r[i] -= out[i];
            }
          }
        }
      }
    }
  });
}

void OmahaSolver::run(Mode m, int trav) {
  if (opts_.browse_only) throw std::logic_error("OmahaSolver: a browse-only solver cannot traverse the tree");
  if (offload_ && first_chance_depth_ < 0) {  // PL4g: a river root through the terminal backend
    switch (m) {
      case Mode::kTrain:
        return offload_river_root<Mode::kTrain>(trav);
      case Mode::kAverage:
        return offload_river_root<Mode::kAverage>(trav);
      case Mode::kBestResponse:
        return offload_river_root<Mode::kBestResponse>(trav);
    }
  }
  if (river_pass()) {
    switch (m) {
      case Mode::kTrain:
        run_river_pass<Mode::kTrain>(trav);
        return;
      case Mode::kAverage:
        run_river_pass<Mode::kAverage>(trav);
        return;
      case Mode::kBestResponse:
        run_river_pass<Mode::kBestResponse>(trav);
        return;
    }
  }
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

// ---------------------------------------------------------------------------
// PL6w: values and equity below the root (docs/design/pl6.md §10.3)
// ---------------------------------------------------------------------------

OmahaNodeValues OmahaSolver::node_values(NodeRef at, const std::array<std::vector<float>, 2>& reach,
                                         bool action_ev) {
  if (opts_.browse_only) throw std::logic_error("OmahaSolver: a browse-only solver cannot traverse the tree");
  if (at.node >= tree_->size()) bad("node_values: no such node");
  const TreeNode& n = tree_->node(at.node);
  if (at.board < 0 || at.board >= num_boards(n.street)) bad("node_values: no such board");
  for (int p = 0; p < 2; ++p)
    if (int(reach[size_t(p)].size()) != num_hands(p)) bad("node_values: reach size");
  const bool actor_rows = action_ev && n.kind == NodeKind::kDecision;
  const auto kids = tree_->children(at.node);
  const int k = n.kind == NodeKind::kDecision ? int(n.num_children) : 0;
  const size_t row = size_t(row_);
  const CardMask bm = board_mask(n.street, at.board);
  const double half = 0.5 * double(tree_->config().starting_pot), big_n = num_combinations_;
  Worker& w = *workers_[0];
  // Opponent reach padded to a full row (the kernels read only the opponent's hands).
  std::vector<float> opp(row, 0.f), out(row, 0.f), cfv;
  OmahaNodeValues v;
  for (int t = 0; t < 2; ++t) {
    const int nt = num_hands(t);
    std::copy(reach[size_t(1 - t)].begin(), reach[size_t(1 - t)].end(), opp.begin());
    std::fill(opp.begin() + num_hands(1 - t), opp.end(), 0.f);
    const bool split = actor_rows && n.player == t;
    if (split) {
      // The actor's children one by one, combined as decision() combines them (same float operations, same
      // order).
      cfv.assign(size_t(k) * row, 0.f);
      for (int a = 0; a < k; ++a)
        walk<Mode::kAverage>(kids[size_t(a)], at.board, t, opp.data(), cfv.data() + size_t(a) * row, w, true);
      std::vector<float> sigma(size_t(k) * row, 0.f);
      normalize(cum_.data() + offset(at.node, at.board), size_t(stride_[t]), k, nt, false, sigma.data(), row,
                w.denom.data());
      for (int a = 0; a < k; ++a) {
        const float* __restrict sg = sigma.data() + size_t(a) * row;
        const float* __restrict c = cfv.data() + size_t(a) * row;
        if (a == 0) {
          for (int i = 0; i < nt; ++i) out[size_t(i)] = sg[i] * c[i];
        } else {
          for (int i = 0; i < nt; ++i) out[size_t(i)] += sg[i] * c[i];
        }
      }
    } else {
      walk<Mode::kAverage>(at.node, at.board, t, opp.data(), out.data(), w, true);
    }
    std::vector<float>& m = v.matchups[size_t(t)];
    m.assign(size_t(nt), 0.f);
    k_fold(*subsets_, hands_[t], hands_[1 - t], t, bm, reach[size_t(1 - t)].data(), 1.0, m.data(), w.ts);
    const double base = half + double(n.commit[t]);
    auto to_ev = [&](float c, float mi) -> float {
      return mi > 0.f ? float(double(c) * big_n / double(mi) + base) : 0.f;
    };
    std::vector<float>& e = v.ev[size_t(t)];
    e.resize(size_t(nt));
    for (int i = 0; i < nt; ++i) e[size_t(i)] = to_ev(out[size_t(i)], m[size_t(i)]);
    if (split) {
      v.action_ev.resize(size_t(k) * size_t(nt));
      for (int a = 0; a < k; ++a)
        for (int i = 0; i < nt; ++i)
          v.action_ev[size_t(a) * size_t(nt) + size_t(i)] =
              to_ev(cfv[size_t(a) * row + size_t(i)], m[size_t(i)]);
    }
  }
  return v;
}

std::vector<int> OmahaSolver::rivers_below(Street s, int b) const {
  std::vector<int> out;
  if (!ranks_) return out;
  if (s == Street::kRiver) {
    out.push_back(river_unique_[size_t(b)]);
    return out;
  }
  const auto [b0, b1] = child_boards(s, b);
  const Street next = Street(street_index(s) + 1);
  for (int cb = b0; cb < b1; ++cb) {
    const std::vector<int> sub = rivers_below(next, cb);
    out.insert(out.end(), sub.begin(), sub.end());
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<float> OmahaSolver::node_equity(NodeRef at, int trav, const std::vector<float>& opp_reach) {
  if (opts_.browse_only || !ranks_ || workers_.empty()) return {};
  if (at.node >= tree_->size()) bad("node_equity: no such node");
  const TreeNode& n = tree_->node(at.node);
  if (at.board < 0 || at.board >= num_boards(n.street)) bad("node_equity: no such board");
  if (trav < 0 || trav > 1 || int(opp_reach.size()) != num_hands(1 - trav)) bad("node_equity: reach size");
  const std::vector<int> rivers = rivers_below(n.street, at.board);
  const int nt = num_hands(trav);
  const size_t row = size_t(row_);
  std::vector<float> opp(row, 0.f);
  std::copy(opp_reach.begin(), opp_reach.end(), opp.begin());
  // Boards in batches, each into its own slot pair (all, win - lose), summed in board order: thread-count
  // independent.
  constexpr size_t kBatch = 16;
  std::vector<float> slots(kBatch * 2 * row, 0.f);
  std::vector<double> all(size_t(nt), 0.0), wl(size_t(nt), 0.0);
  for (size_t b0 = 0; b0 < rivers.size(); b0 += kBatch) {
    const size_t b1 = std::min(rivers.size(), b0 + kBatch);
    auto one = [&](size_t j, int wi) {
      Worker& w = *workers_[size_t(wi)];
      const int ub = rivers[j];
      float* a = slots.data() + (j - b0) * 2 * row;
      float* d = a + row;
      k_fold(*subsets_, hands_[trav], hands_[1 - trav], trav, ranks_->board_mask(ub), opp.data(), 1.0, a,
             w.ts);
      k_showdown(*subsets_, *ranks_, trav, ub, opp.data(), 1.0, 0.0, d, w.ts);
    };
    if (pool_->num_threads() > 1 && b1 - b0 > 1)
      pool_->parallel_for(b0, b1, 1, one);
    else
      for (size_t j = b0; j < b1; ++j) one(j, 0);
    for (size_t j = b0; j < b1; ++j) {
      const float* a = slots.data() + (j - b0) * 2 * row;
      const float* d = a + row;
      for (int i = 0; i < nt; ++i) {
        all[size_t(i)] += double(a[i]);
        wl[size_t(i)] += double(d[i]);
      }
    }
  }
  std::vector<float> eq(size_t(nt), 0.f);
  const CardMask bm = board_mask(n.street, at.board);
  for (int i = 0; i < nt; ++i)
    if (all[size_t(i)] > 0 && !(hands_[trav].masks[size_t(i)] & bm))
      eq[size_t(i)] = float((wl[size_t(i)] + all[size_t(i)]) / (2 * all[size_t(i)]));
  return eq;
}

}  // namespace gs
