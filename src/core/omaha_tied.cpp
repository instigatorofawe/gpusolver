// Arena-free bucket-tied exact CFR for K-card heads-up postflop trees (PL10b / PL14).
#include "gpusolver/omaha_tied.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/tree_layout.hpp"

// Match OmahaSolver / omaha_terminal floating-point contraction semantics.
#pragma clang fp contract(off)

namespace gs {

namespace {

constexpr int kPad = 16;
constexpr int kTile = 2048;
int padded(int n) { return (n + kPad - 1) / kPad * kPad; }

[[noreturn]] void bad_tied(const std::string& m) { throw std::invalid_argument("OmahaTied: " + m); }

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

uint64_t splitmix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

uint64_t pack_board_key(std::span<const Card> board) {
  uint64_t key = uint64_t(board.size());
  for (Card c : board) key = (key << 6) | uint64_t(c);
  return key;
}

int deterministic_chunk_count(int nb, size_t table_size) {
  if (nb <= 1) return 1;
  const int cap = table_size > 500000 ? 8 : 16;
  return std::min(nb, cap);
}

// ---------------------------------------------------------------------------
// Shared TiedCore (state per template node x bucket x action)
// ---------------------------------------------------------------------------

struct TiedCore {
  const ActionTree* tree = nullptr;
  TiedTables tables;
  std::vector<size_t> infoset_base;
  size_t total_infosets = 0;
  std::array<std::vector<uint32_t>, 2> nodes_of;
  std::vector<double> R;
  std::vector<double> C;
  std::vector<double> acc;
  std::vector<double> reach_acc;
  std::vector<float> cur_sigma;
  DiscountFactors df{};
  uint32_t iteration = 0;
  bool in_iteration = false;

  TiedCore(const ActionTree& t, const std::array<uint32_t, kNumStreets>& num_buckets) : tree(&t), tables(t, num_buckets) {
    infoset_base.assign(t.size(), SIZE_MAX);
    total_infosets = 0;
    for (uint32_t n = 0; n < t.size(); ++n) {
      if (tables.actions[n] == 0) continue;
      infoset_base[n] = total_infosets;
      total_infosets += size_t(tables.buckets[n]);
      nodes_of[size_t(tables.actor[n])].push_back(n);
    }
    R.assign(tables.size, 0.0);
    C.assign(tables.size, 0.0);
    acc.assign(tables.size, 0.0);
    reach_acc.assign(total_infosets, 0.0);
    cur_sigma.assign(tables.size, 0.0f);
  }

  void refresh_sigma(int q, bool use_average = false) {
    const std::vector<double>& src = use_average ? C : R;
    for (uint32_t n : nodes_of[size_t(q)]) {
      const int k = tables.actions[n];
      const uint32_t nb = tables.buckets[n];
      const size_t base = tables.base[n];
      const float uniform = 1.0f / float(k);
      for (uint32_t b = 0; b < nb; ++b) {
        const size_t off = base + size_t(b) * size_t(k);
        float denom = 0.0f;
        for (int a = 0; a < k; ++a) {
          const float rf = float(src[off + size_t(a)]);
          const float x = rf > 0.0f ? rf : 0.0f;
          cur_sigma[off + size_t(a)] = x;
          denom = a == 0 ? x : denom + x;
        }
        if (std::bit_cast<uint32_t>(denom) == 0u) {
          for (int a = 0; a < k; ++a) cur_sigma[off + size_t(a)] = uniform;
        } else {
          for (int a = 0; a < k; ++a) cur_sigma[off + size_t(a)] /= denom;
        }
      }
    }
  }

  void zero_acc(int p) {
    for (uint32_t n : nodes_of[size_t(p)]) {
      const size_t base = tables.base[n];
      const size_t len = size_t(tables.buckets[n]) * size_t(tables.actions[n]);
      std::fill(acc.begin() + ptrdiff_t(base), acc.begin() + ptrdiff_t(base + len), 0.0);
      const size_t ib = infoset_base[n];
      std::fill(reach_acc.begin() + ptrdiff_t(ib), reach_acc.begin() + ptrdiff_t(ib + tables.buckets[n]), 0.0);
    }
  }

  void apply(int p, const OmahaTiedOptions& opts) {
    const double alpha = double(df.alpha);
    const double beta = double(df.beta);
    const double gamma = double(df.gamma);
    const double t1 = double(iteration + 1);
    const double iter_w = opts.average_mode == TiedAverageMode::kLinear
                              ? t1
                              : (opts.average_mode == TiedAverageMode::kDcfrWeighted ||
                                         opts.average_mode == TiedAverageMode::kReachWeighted
                                     ? std::pow(t1, opts.dcfr.gamma)
                                     : 1.0);
    for (uint32_t n : nodes_of[size_t(p)]) {
      const int k = tables.actions[n];
      const uint32_t nb = tables.buckets[n];
      const size_t base = tables.base[n];
      const size_t ib = infoset_base[n];
      for (uint32_t b = 0; b < nb; ++b) {
        const size_t off = base + size_t(b) * size_t(k);
        double* r = R.data() + off;
        double* c = C.data() + off;
        const double* x = acc.data() + off;
        const float* s = cur_sigma.data() + off;
        const double rw = opts.average_mode == TiedAverageMode::kReachWeighted ? iter_w * reach_acc[ib + b] : iter_w;
        for (int a = 0; a < k; ++a) {
          const double coef = std::signbit(r[a]) ? beta : alpha;
          r[a] = r[a] * coef + x[a];
          if (opts.average_mode == TiedAverageMode::kLegacyUnweighted) {
            c[a] = c[a] * gamma + double(s[a]);
          } else {
            c[a] += rw * double(s[a]);
          }
        }
      }
    }
  }

  std::vector<double> average_strategy(uint32_t node, uint32_t bucket) const {
    if (node >= tables.actions.size() || tables.actions[node] == 0)
      bad_tied("average_strategy: not a decision node");
    if (bucket >= tables.buckets[node]) throw std::out_of_range("OmahaTied::average_strategy: bucket out of range");
    const int k = tables.actions[node];
    const size_t off = tables.entry(node, bucket, 0);
    std::vector<double> out(size_t(k), 0.0);
    double sum = 0.0;
    for (int a = 0; a < k; ++a) {
      const double v = C[off + size_t(a)];
      if (v > 0.0) {
        out[size_t(a)] = v;
        sum += v;
      }
    }
    if (sum > 0.0) {
      for (int a = 0; a < k; ++a) out[size_t(a)] /= sum;
    } else {
      for (int a = 0; a < k; ++a) out[size_t(a)] = 1.0 / double(k);
    }
    return out;
  }

  std::vector<double> current_strategy(uint32_t node, uint32_t bucket) const {
    if (node >= tables.actions.size() || tables.actions[node] == 0)
      bad_tied("current_strategy: not a decision node");
    if (bucket >= tables.buckets[node]) throw std::out_of_range("OmahaTied::current_strategy: bucket out of range");
    const int k = tables.actions[node];
    const size_t off = tables.entry(node, bucket, 0);
    std::vector<double> out(size_t(k), 0.0);
    double sum = 0.0;
    for (int a = 0; a < k; ++a) {
      const double v = R[off + size_t(a)];
      if (v > 0.0) {
        out[size_t(a)] = v;
        sum += v;
      }
    }
    if (sum > 0.0) {
      for (int a = 0; a < k; ++a) out[size_t(a)] /= sum;
    } else {
      for (int a = 0; a < k; ++a) out[size_t(a)] = 1.0 / double(k);
    }
    return out;
  }

  size_t table_bytes() const {
    return (R.size() + C.size() + acc.size() + reach_acc.size()) * sizeof(double) + cur_sigma.size() * sizeof(float);
  }
};

// ---------------------------------------------------------------------------
// Tree shape & PL4g offload plan
// ---------------------------------------------------------------------------

struct TiedShape {
  std::vector<int> depth_actions;
  std::vector<bool> chance_at;
  int first_chance_depth = -1;
  int par_width = 1;
  int walk_lanes = 1;
  int walk_sd_lanes = 1;
  int max_children = 1;
};

TiedShape compute_tied_shape(const ActionTree& tree) {
  TiedShape sh;
  sh.depth_actions.assign(size_t(tree.max_depth()) + 2, 1);
  sh.chance_at.assign(sh.depth_actions.size(), false);
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.kind == NodeKind::kDecision) {
      sh.depth_actions[n.depth] = std::max(sh.depth_actions[n.depth], int(n.num_children));
      sh.max_children = std::max(sh.max_children, int(n.num_children));
      int t = 0, sd = 0;
      for (uint32_t c : tree.children(i)) {
        t += tree.is_terminal(c) ? 1 : 0;
        sd += tree.node(c).kind == NodeKind::kShowdown ? 1 : 0;
      }
      sh.walk_lanes = std::max(sh.walk_lanes, t);
      sh.walk_sd_lanes = std::max(sh.walk_sd_lanes, sd);
    } else if (n.kind == NodeKind::kChance) {
      sh.chance_at[n.depth] = true;
      if (sh.first_chance_depth < 0 || n.depth < sh.first_chance_depth) sh.first_chance_depth = n.depth;
    }
  }
  const int nb0 = 3 + street_index(tree.config().initial_street);
  if (sh.first_chance_depth >= 0) {
    sh.par_width = kNumCards - nb0;
  } else {
    const TreeNode& root = tree.node(0);
    sh.par_width = root.kind == NodeKind::kDecision ? std::max(1, int(root.num_children)) : 1;
  }
  return sh;
}

struct TiedOffloadPlan {
  uint32_t root = 0;
  std::vector<uint32_t> order;
  std::array<std::vector<int32_t>, 2> opp_reach;  // [trav][node]
  std::array<std::vector<int32_t>, 2> own_reach;  // [trav][node]
  std::vector<int32_t> out;                       // [node]: terminal or decision slot
  std::vector<uint32_t> terminals;                // showdowns first, then folds
  std::array<std::vector<uint32_t>, 2> trav_decs; // [trav]: decision nodes of trav in plan.order
  int opp_reach_rows = 1;
  int own_reach_rows = 1;
  int terms = 0;
  int decs = 0;
  int max_k = 1;
};

void build_offload_plans(const ActionTree& tree, std::vector<TiedOffloadPlan>& plans, std::vector<int32_t>& plan_of) {
  auto make_one = [&](uint32_t root, TiedOffloadPlan& p) {
    p.root = root;
    std::vector<uint32_t> stack{root};
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      p.order.push_back(n);
      if (tree.node(n).kind == NodeKind::kChance)
        throw std::logic_error("OmahaTied: chance node in river offload plan");
      const auto kids = tree.children(n);
      for (size_t a = kids.size(); a-- > 0;) stack.push_back(kids[a]);
    }
    p.out.assign(tree.size(), -1);
    for (NodeKind kind : {NodeKind::kShowdown, NodeKind::kFold})
      for (uint32_t n : p.order)
        if (tree.node(n).kind == kind) {
          p.out[n] = int32_t(p.terminals.size());
          p.terminals.push_back(n);
        }
    p.terms = int(p.terminals.size());
    for (uint32_t n : p.order) {
      const TreeNode& nd = tree.node(n);
      if (nd.kind == NodeKind::kDecision) {
        p.out[n] = p.decs++;
        p.max_k = std::max(p.max_k, int(nd.num_children));
        p.trav_decs[size_t(nd.player)].push_back(n);
      }
    }
    p.opp_reach_rows = 1;
    p.own_reach_rows = 1;
    for (int trav = 0; trav < 2; ++trav) {
      auto& orow = p.opp_reach[size_t(trav)];
      auto& wrow = p.own_reach[size_t(trav)];
      orow.assign(tree.size(), -1);
      wrow.assign(tree.size(), -1);
      orow[root] = 0;
      wrow[root] = 0;
      int next_o = 1, next_w = 1;
      for (uint32_t n : p.order) {
        const TreeNode& nd = tree.node(n);
        if (nd.kind != NodeKind::kDecision) continue;
        const auto kids = tree.children(n);
        for (size_t a = 0; a < kids.size(); ++a) {
          orow[kids[a]] = nd.player == trav ? orow[n] : next_o + int(a);
          wrow[kids[a]] = nd.player == trav ? next_w + int(a) : wrow[n];
        }
        if (nd.player != trav) next_o += int(kids.size());
        if (nd.player == trav) next_w += int(kids.size());
      }
      p.opp_reach_rows = std::max(p.opp_reach_rows, next_o);
      p.own_reach_rows = std::max(p.own_reach_rows, next_w);
    }
  };

  plans.clear();
  plan_of.assign(tree.size(), -1);
  if (tree.config().initial_street == Street::kRiver) {
    plans.emplace_back();
    make_one(0, plans.back());
    plan_of[0] = 0;
    return;
  }
  if (tree.config().initial_street == Street::kTurn) {
    for (uint32_t n = 0; n < tree.size(); ++n) {
      if (tree.node(n).kind != NodeKind::kChance) continue;
      plan_of[n] = int32_t(plans.size());
      plans.emplace_back();
      make_one(tree.children(n)[0], plans.back());
    }
  }
}

// ---------------------------------------------------------------------------
// Per-board streaming engine (shared by OmahaTiedSolver & OmahaTiedTrainer)
// ---------------------------------------------------------------------------

struct BoardEngine {
  struct Worker {
    std::vector<float> buf;
    std::vector<double> dbuf;
    std::vector<size_t> sigma, cfv, creach, own_r;
    std::vector<size_t> acc;
    TerminalScratch ts;
    std::vector<TerminalTask> tasks;
    std::unique_ptr<OmahaRiverRanks> stream_ranks;
    CardMask cached_river_mask = 0;
    // Per-worker 1-board-per-street bucket scratch when bucket cache is disabled (large flops):
    std::array<int, kNumStreets> cached_bid_board{-1, -1, -1};
    std::array<std::array<std::vector<uint32_t>, 2>, kNumStreets> scratch_bids;
    std::array<std::array<bool, 2>, kNumStreets> scratch_valid{};

    float* sigma_row(int d) { return buf.data() + sigma[size_t(d)]; }
    float* cfv_row(int d) { return buf.data() + cfv[size_t(d)]; }
    float* creach_row(int d) { return buf.data() + creach[size_t(d)]; }
    float* own_row(int d) { return buf.data() + own_r[size_t(d)]; }
    double* acc_row(int d) { return dbuf.data() + acc[size_t(d)]; }
  };

  const ActionTree* tree_ = nullptr;
  Variant variant_ = Variant::kPlo4;
  OmahaTiedOptions opts_;
  std::vector<Card> root_board_;
  std::array<HandSet, 2> hands_;
  bool same_hands_ = false;
  int max_hands_ = 0;
  int row_ = 0;

  std::array<std::vector<BoardInstance>, kNumStreets> boards_;
  std::array<std::vector<uint32_t>, kNumStreets> child_begin_;
  std::vector<int32_t> river_unique_;
  std::unique_ptr<SubsetIndex> subsets_;
  std::unique_ptr<OmahaRiverRanks> ranks_;
  bool streaming_ranks_ = false;
  bool has_showdown_ = false;

  // Bucket id cache (optional, capped by max_bucket_cache_bytes).
  bool cache_buckets_ = false;
  std::array<std::array<std::vector<uint32_t>, kNumStreets>, 2> bucket_cache_;
  OmahaBucketFn bucket_fn_;

  std::array<std::vector<double>, 2> payoff_;
  std::vector<double> rake_pay_;
  double num_combinations_ = 0.0;
  std::array<std::vector<float>, 2> root_reach_;
  std::array<std::vector<float>, 2> root_cfv_;

  TiedShape shape_;
  ThreadPool* pool_ = nullptr;
  std::vector<std::unique_ptr<Worker>> workers_;
  std::vector<float> slots_;
  std::vector<float> root_creach_;
  std::vector<float> root_own_;

  // Deterministic chunk buffers for parallel chance nodes.
  std::vector<std::vector<double>> chunk_acc_;
  std::vector<std::vector<double>> chunk_reach_;

  // PL4g offload state (river and turn roots when opts_.terminals is set).
  bool offloads_ = false;
  std::unique_ptr<OmahaTerminalBackend> offload_;
  std::vector<TiedOffloadPlan> offload_plans_;
  std::vector<int32_t> offload_plan_of_;
  std::vector<float> of_dec_;
  std::vector<float> of_own_;
  std::vector<OmahaTerminalTask> of_tasks_;

  BoardEngine(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
              const TiedTables& tables, OmahaBucketFn bucket_fn, const OmahaTiedOptions& opts, ThreadPool* pool)
      : tree_(&tree),
        variant_(variant),
        opts_(opts),
        root_board_(std::move(board)),
        hands_(std::move(hands)),
        bucket_fn_(std::move(bucket_fn)),
        pool_(pool) {
    const int K = hole_cards(variant);
    const TreeConfig& cfg = tree.config();
    const int nb0 = int(root_board_.size());
    if (nb0 != 3 + street_index(cfg.initial_street)) bad_tied("board size does not match tree initial street");
    CardMask root_mask = 0;
    for (Card c : root_board_) {
      if (c >= kNumCards || (root_mask & card_bit(c))) bad_tied("bad board");
      root_mask |= card_bit(c);
    }
    for (int p = 0; p < 2; ++p) {
      const HandSet& h = hands_[p];
      if (h.k != K) bad_tied("hand card count mismatch");
      if (h.size() == 0) bad_tied("empty hand set");
      if (h.cards.size() != h.ids.size() || h.masks.size() != h.ids.size() || h.weights.size() != h.ids.size())
        bad_tied("inconsistent hand set");
      for (int i = 0; i < h.size(); ++i) {
        if (i > 0 && h.ids[size_t(i)] <= h.ids[size_t(i - 1)]) bad_tied("hand ids must ascend");
        if (h.masks[size_t(i)] & root_mask) bad_tied("hand touches board");
        if (!(h.weights[size_t(i)] > 0.f) || !std::isfinite(h.weights[size_t(i)]))
          bad_tied("weights must be finite and > 0");
      }
      root_reach_[p] = h.weights;
      root_cfv_[p].assign(size_t(h.size()), 0.f);
    }
    if (!bucket_fn_) bad_tied("bucket_fn is empty");
    same_hands_ = (hands_[0].ids == hands_[1].ids);
    max_hands_ = std::max(hands_[0].size(), hands_[1].size());
    row_ = padded(max_hands_);

    // Enumerate boards.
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

    shape_ = compute_tied_shape(tree);
    has_showdown_ = tree.count(NodeKind::kShowdown) > 0;
    const size_t per_board_rank_bytes = size_t(hands_[0].size()) + size_t(hands_[1].size()) + 256 * 2 + 2 + 8 + 5;
    const size_t est_rank_bytes = has_showdown_ ? (unique.size() * per_board_rank_bytes) : 0;

    std::array<bool, kNumStreets> street_used{};
    for (uint32_t n = 0; n < tree.size(); ++n)
      if (tree.node(n).kind == NodeKind::kDecision) street_used[size_t(street_index(tree.node(n).street))] = true;
    size_t est_bucket_bytes = 0;
    const int n_players_cached = same_hands_ ? 1 : 2;
    for (int si = s0; si < kNumStreets; ++si) {
      if (!street_used[size_t(si)] || boards_[size_t(si)].empty()) continue;
      for (int p = 0; p < n_players_cached; ++p)
        est_bucket_bytes += boards_[size_t(si)].size() * size_t(hands_[size_t(p)].size()) * sizeof(uint32_t);
    }

    const bool ranks_fit = !has_showdown_ || (est_rank_bytes <= opts_.max_rank_table_bytes);
    const bool buckets_fit = est_bucket_bytes <= opts_.max_bucket_cache_bytes;
    const bool try_offload = bool(opts_.terminals) &&
                             (cfg.initial_street == Street::kRiver || cfg.initial_street == Street::kTurn) &&
                             ranks_fit && buckets_fit;

    subsets_ = std::make_unique<SubsetIndex>(hands_[0], hands_[1], opts_.batch_terminals && !try_offload);
    if (has_showdown_) {
      if (ranks_fit) {
        ranks_ = std::make_unique<OmahaRiverRanks>(variant_info(variant).exactly_two, hands_[0], hands_[1], unique,
                                                   pool_);
        streaming_ranks_ = false;
      } else {
        streaming_ranks_ = true;
      }
    }

    if (try_offload) {
      OmahaTerminalSetup setup;
      setup.hands[0] = &hands_[0];
      setup.hands[1] = &hands_[1];
      setup.subsets = subsets_.get();
      setup.ranks = ranks_.get();
      setup.pool = pool_;
      offload_ = opts_.terminals(setup);
      offloads_ = bool(offload_);
      if (!offloads_ && opts_.batch_terminals && K <= 4 && !subsets_->has_ids16()) {
        subsets_ = std::make_unique<SubsetIndex>(hands_[0], hands_[1], /*with_ids16=*/true);
      }
    }

    const bool use_batch = opts_.batch_terminals && !offloads_;
    cache_buckets_ = buckets_fit;
    if (cache_buckets_) precompute_buckets(tables, s0);

    // Compatible initial weights & N.
    double ncomb = 0.0;
    {
      const HandSet& t = hands_[0];
      const HandSet& o = hands_[1];
      const int M = subsets_->per_hand();
      std::vector<double> bins(subsets_->num_bins(), 0.0);
      double total = 0.0;
      for (int j = 0; j < o.size(); ++j) {
        const double w = o.weights[size_t(j)];
        total += w;
        const uint32_t* id = subsets_->ids(1, j);
        for (int m = 0; m < M; ++m) bins[id[m]] += w;
      }
      for (int i = 0; i < t.size(); ++i) {
        double acc = total;
        const uint32_t* id = subsets_->ids(0, i);
        for (int m = 0; m < M; ++m) acc += (std::popcount(subsets_->bin_mask(id[m])) & 1 ? -1.0 : 1.0) * bins[id[m]];
        const int32_t sj = subsets_->same_hand(0, i);
        if (sj >= 0) acc += (K & 1 ? -1.0 : 1.0) * double(o.weights[size_t(sj)]);
        ncomb += double(t.weights[size_t(i)]) * acc;
      }
    }
    num_combinations_ = ncomb;
    if (!(num_combinations_ > 0.0)) bad_tied("no valid hand pair");

    // Payoffs & rake_pay.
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

    // Allocate workers.
    const int threads = pool_->num_threads();
    const size_t depths = shape_.depth_actions.size();
    const size_t row = size_t(row_);
    const int lanes = std::clamp(shape_.walk_lanes, 1, terminal_lane_cap(K));
    const int sd_lanes = std::clamp(shape_.walk_sd_lanes, 1, lanes);
    workers_.resize(size_t(threads));
    for (size_t wi = 0; wi < size_t(threads); ++wi) {
      auto wk = std::make_unique<Worker>();
      wk->sigma.assign(depths, SIZE_MAX);
      wk->cfv.assign(depths, SIZE_MAX);
      wk->creach.assign(depths, SIZE_MAX);
      wk->own_r.assign(depths, SIZE_MAX);
      wk->acc.assign(depths, SIZE_MAX);
      const size_t d_start =
          wi == 0 ? 0 : (shape_.first_chance_depth >= 0 ? size_t(shape_.first_chance_depth + 1) : size_t(1));
      size_t f = 0, d64 = 0;
      for (size_t d = d_start; d < depths; ++d) {
        const size_t k = size_t(shape_.depth_actions[d]);
        wk->sigma[d] = f;
        f += k * row;
        wk->cfv[d] = f;
        f += k * row;
        wk->creach[d] = f;
        f += row;
        wk->own_r[d] = f;
        f += row;
        if (shape_.chance_at[d]) {
          wk->acc[d] = d64;
          d64 += row;
        }
      }
      wk->buf.assign(f, 0.f);
      wk->dbuf.assign(d64, 0.0);
      if (use_batch) {
        wk->tasks.reserve(size_t(shape_.max_children));
        wk->ts.reserve_batch(*subsets_, hands_[0].size(), hands_[1].size(), lanes, sd_lanes, has_showdown_);
      } else {
        wk->ts.reserve(subsets_->num_bins(), max_hands_, max_hands_);
      }
      if (streaming_ranks_ && !unique.empty()) {
        wk->stream_ranks = std::make_unique<OmahaRiverRanks>(variant_info(variant).exactly_two, hands_[0], hands_[1],
                                                             std::vector<std::array<Card, 5>>{unique[0]}, nullptr);
        wk->cached_river_mask = wk->stream_ranks->board_mask(0);
      }
      workers_[wi] = std::move(wk);
    }

    if (threads > 1 && !offloads_) {
      slots_.assign(size_t(shape_.par_width) * row, 0.f);
      if (shape_.first_chance_depth < 0) {
        root_creach_.assign(size_t(shape_.par_width) * row, 0.f);
        root_own_.assign(size_t(shape_.par_width) * row, 0.f);
      }
    }

    if (offloads_) {
      build_offload_plans(tree, offload_plans_, offload_plan_of_);
      const int max_nb = cfg.initial_street == Street::kRiver
                             ? 1
                             : std::min(std::max(opts_.offload_boards, 1), kNumCards - 4);
      size_t max_r = row, max_t = row, max_d = row, max_w = row, max_tasks = 1;
      for (const auto& p : offload_plans_) {
        max_r = std::max(max_r, size_t(max_nb) * size_t(p.opp_reach_rows) * row);
        max_w = std::max(max_w, size_t(max_nb) * size_t(p.own_reach_rows) * row);
        max_t = std::max(max_t, size_t(max_nb) * size_t(std::max(p.terms, 1)) * row);
        max_d = std::max(max_d, size_t(max_nb) * size_t(std::max(p.decs, 1)) * row);
        max_tasks = std::max(max_tasks, size_t(max_nb) * size_t(std::max(p.terms, 1)));
      }
      offload_->host_rows(0, max_r);
      offload_->host_rows(1, max_t);
      of_dec_.resize(max_d);
      of_own_.resize(max_w);
      of_tasks_.reserve(max_tasks);
    }
  }

  void precompute_buckets(const TiedTables& tables, int s0) {
    const int n_players_cached = same_hands_ ? 1 : 2;
    for (int si = s0; si < kNumStreets; ++si) {
      const Street st = Street(si);
      const int nb = int(boards_[size_t(si)].size());
      if (nb == 0) continue;
      // Only compute streets that actually have decision nodes in the tree.
      bool street_used = false;
      for (uint32_t n = 0; n < tree_->size(); ++n)
        if (tree_->node(n).kind == NodeKind::kDecision && tree_->node(n).street == st) street_used = true;
      if (!street_used) continue;
      const uint32_t max_b = tables.num_buckets[size_t(si)];
      for (int p = 0; p < n_players_cached; ++p) {
        const size_t nh = size_t(hands_[size_t(p)].size());
        auto& vec = bucket_cache_[size_t(p)][size_t(si)];
        vec.assign(size_t(nb) * nh, kNoTiedBucket);
        auto fill_board = [&](size_t b, int) {
          const BoardInstance& bi = boards_[size_t(si)][b];
          const std::span<const Card> cards(bi.cards.data(), size_t(bi.num_cards));
          uint32_t* out = vec.data() + b * nh;
          bucket_fn_(st, cards, hands_[size_t(p)], out);
          CardMask bm = 0;
          for (Card c : cards) bm |= card_bit(c);
          const auto& masks = hands_[size_t(p)].masks;
          for (size_t i = 0; i < nh; ++i) {
            if (masks[i] & bm) {
              out[i] = kNoTiedBucket;
            } else if (out[i] >= max_b) {
              throw std::invalid_argument("OmahaTied: bucket id out of range for live hand");
            }
          }
        };
        if (pool_->num_threads() > 1 && nb > 1)
          pool_->parallel_for(0, size_t(nb), 1, fill_board);
        else
          for (size_t b = 0; b < size_t(nb); ++b) fill_board(b, 0);
      }
    }
  }

  const uint32_t* buckets_for(int p, Street st, int board, const TiedTables& tables, Worker& w) const {
    const int si = street_index(st);
    const int sp = same_hands_ ? 0 : p;
    const size_t nh = size_t(hands_[size_t(sp)].size());
    if (cache_buckets_) return bucket_cache_[size_t(sp)][size_t(si)].data() + size_t(board) * nh;
    if (w.cached_bid_board[size_t(si)] != board) {
      w.cached_bid_board[size_t(si)] = board;
      w.scratch_valid[size_t(si)] = {false, false};
    }
    if (!w.scratch_valid[size_t(si)][size_t(sp)]) {
      auto& vec = w.scratch_bids[size_t(si)][size_t(sp)];
      vec.resize(nh);
      const BoardInstance& bi = boards_[size_t(si)][size_t(board)];
      const std::span<const Card> cards(bi.cards.data(), size_t(bi.num_cards));
      bucket_fn_(st, cards, hands_[size_t(sp)], vec.data());
      CardMask bm = 0;
      for (Card c : cards) bm |= card_bit(c);
      const auto& masks = hands_[size_t(sp)].masks;
      const uint32_t max_b = tables.num_buckets[size_t(si)];
      for (size_t i = 0; i < nh; ++i) {
        if (masks[i] & bm) {
          vec[i] = kNoTiedBucket;
        } else if (vec[i] >= max_b) {
          throw std::invalid_argument("OmahaTied: bucket id out of range for live hand");
        }
      }
      w.scratch_valid[size_t(si)][size_t(sp)] = true;
    }
    return w.scratch_bids[size_t(si)][size_t(sp)].data();
  }

  std::pair<int, int> child_boards(Street s, int b) const {
    const auto& cb = child_begin_[size_t(street_index(s))];
    return {int(cb[size_t(b)]), int(cb[size_t(b) + 1])};
  }

  CardMask board_mask(Street s, int b) const {
    const BoardInstance& bi = boards_[size_t(street_index(s))][size_t(b)];
    CardMask m = 0;
    for (int i = 0; i < bi.num_cards; ++i) m |= card_bit(bi.cards[size_t(i)]);
    return m;
  }

  const OmahaRiverRanks* ensure_river_ranks(int board, Worker& w, int& out_rb) const {
    if (!has_showdown_) {
      out_rb = -1;
      return nullptr;
    }
    if (!streaming_ranks_) {
      out_rb = river_unique_[size_t(board)];
      return ranks_.get();
    }
    const BoardInstance& bi = boards_[size_t(street_index(Street::kRiver))][size_t(board)];
    CardMask bm = 0;
    for (int i = 0; i < 5; ++i) bm |= card_bit(bi.cards[size_t(i)]);
    if (w.cached_river_mask != bm) {
      w.stream_ranks->reset_board(0, variant_info(variant_).exactly_two, hands_[0], hands_[1], bi.cards);
      w.cached_river_mask = bm;
    }
    out_rb = 0;
    return w.stream_ranks.get();
  }

  void eval_terminal(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w) const {
    const TreeNode& n = tree_->node(node);
    if (n.kind == NodeKind::kShowdown) {
      int rb = -1;
      const OmahaRiverRanks* rk = ensure_river_ranks(board, w, rb);
      k_showdown(*subsets_, *rk, trav, rb, reach, payoff_[size_t(trav)][node], rake_pay_[node], out, w.ts);
    } else {
      k_fold(*subsets_, hands_[size_t(trav)], hands_[size_t(1 - trav)], trav, board_mask(n.street, board), reach,
             payoff_[size_t(trav)][node], out, w.ts);
    }
  }

  void eval_terminal_batch(Street s, int board, int trav, std::span<const TerminalTask> tasks, Worker& w) const {
    int rb = -1;
    const OmahaRiverRanks* rk = nullptr;
    if (s == Street::kRiver && has_showdown_) {
      bool any_sd = false;
      for (const TerminalTask& t : tasks) any_sd = any_sd || t.showdown;
      if (any_sd) rk = ensure_river_ranks(board, w, rb);
    }
    k_terminals(*subsets_, hands_[size_t(trav)], hands_[size_t(1 - trav)], rk, trav, rb, board_mask(s, board), tasks,
                w.ts);
  }

  void set_root_reach(int q, std::span<const float> reach) {
    if (q < 0 || q > 1 || int(reach.size()) != hands_[size_t(q)].size())
      bad_tied("set_root_reach: size mismatch");
    for (float x : reach)
      if (!(x >= 0.f) || !std::isfinite(x)) bad_tied("set_root_reach: weights must be finite and >= 0");
    std::copy(reach.begin(), reach.end(), root_reach_[size_t(q)].begin());
  }

  // ---- Offload batched river pass (PL4g seam) ----
  void offload_terminal(uint32_t node, int board, int trav, const float* reach, float* out, OmahaTiedStats& stats) {
    const auto t0 = std::chrono::steady_clock::now();
    const TreeNode& n = tree_->node(node);
    const size_t no = size_t(hands_[size_t(1 - trav)].size());
    const size_t nt = size_t(hands_[size_t(trav)].size());
    float* R = offload_->host_rows(0, no);
    std::copy(reach, reach + no, R);
    float* T = offload_->host_rows(1, nt);
    OmahaTerminalTask k;
    k.board = board_mask(n.street, board);
    k.payoff = payoff_[size_t(trav)][node];
    if (n.kind == NodeKind::kShowdown) {
      k.kind = kOmahaShowdown;
      k.river = uint32_t(river_unique_[size_t(board)]);
      k.rake_pay = rake_pay_[node];
    }
    of_tasks_.assign(1, k);
    offload_->evaluate(trav, R, no, T, nt, of_tasks_);
    std::copy(T, T + nt, out);
    stats.offload_s += seconds_since(t0);
  }

  void offload_batch(const TiedOffloadPlan& plan, int trav, int b0, int nb, const float* opp_root,
                     const float* own_root, const TiedCore& core, bool accumulate, bool track_own, double weight,
                     std::vector<std::vector<double>>* chunk_acc, std::vector<std::vector<double>>* chunk_reach,
                     int chance_b0, int chance_nb, int chunks, double* direct_acc, double* direct_reach,
                     OmahaTiedStats& stats) {
    const size_t row = size_t(row_);
    const int nt = hands_[size_t(trav)].size(), no = hands_[size_t(1 - trav)].size();
    const size_t rblock = size_t(plan.opp_reach_rows) * row;
    const size_t wblock = size_t(plan.own_reach_rows) * row;
    const size_t tblock = size_t(std::max(plan.terms, 1)) * row;
    const size_t dblock = size_t(std::max(plan.decs, 1)) * row;
    float* R = offload_->host_rows(0, size_t(nb) * rblock);
    float* T = offload_->host_rows(1, size_t(nb) * tblock);
    if (of_dec_.size() < size_t(nb) * dblock) of_dec_.resize(size_t(nb) * dblock);
    if (track_own && of_own_.size() < size_t(nb) * wblock) of_own_.resize(size_t(nb) * wblock);
    float* D = of_dec_.data();
    float* W = track_own ? of_own_.data() : nullptr;

    const auto& orow = plan.opp_reach[size_t(trav)];
    const auto& wrow = plan.own_reach[size_t(trav)];
    auto reach_of = [&](int b, uint32_t n) { return R + size_t(b) * rblock + size_t(orow[n]) * row; };
    auto own_of = [&](int b, uint32_t n) { return W + size_t(b) * wblock + size_t(wrow[n]) * row; };
    auto out_of = [&](int b, uint32_t n) {
      return tree_->node(n).kind == NodeKind::kDecision ? D + size_t(b) * dblock + size_t(plan.out[n]) * row
                                                        : T + size_t(b) * tblock + size_t(plan.out[n]) * row;
    };

    const size_t otiles = size_t((no + kTile - 1) / kTile);
    const size_t ttiles = size_t((nt + kTile - 1) / kTile);
    const int opp = 1 - trav;
    const int si = street_index(Street::kRiver);
    const int sp_opp = same_hands_ ? 0 : opp;
    const int sp_trav = same_hands_ ? 0 : trav;

    // 1a. Opponent reach top-down.
    const auto& opp_bcache = bucket_cache_[size_t(sp_opp)][size_t(si)];
    const auto& trav_bcache = bucket_cache_[size_t(sp_trav)][size_t(si)];
    pool_->parallel_for(0, size_t(nb) * otiles, 1, [&](size_t item, int) {
      const int b = int(item / otiles), j0 = int(item % otiles) * kTile, j1 = std::min(no, j0 + kTile);
      const int board = b0 + b;
      const uint32_t* bids = opp_bcache.empty() ? nullptr : (opp_bcache.data() + size_t(board) * size_t(no));
      std::copy(opp_root + j0, opp_root + j1, reach_of(b, plan.root) + j0);
      for (uint32_t node : plan.order) {
        const TreeNode& nd = tree_->node(node);
        if (nd.kind != NodeKind::kDecision || nd.player == trav) continue;
        const int k = nd.num_children;
        const float* sig = core.cur_sigma.data() + core.tables.base[node];
        const float* __restrict r = reach_of(b, node);
        float* dst = reach_of(b, tree_->children(node)[0]);
        const float uniform = 1.0f / float(k);
        for (int a = 0; a < k; ++a) {
          float* __restrict c = dst + size_t(a) * row;
          for (int j = j0; j < j1; ++j) {
            const uint32_t bk = bids[j];
            const float s = bk == kNoTiedBucket ? uniform : sig[size_t(bk) * size_t(k) + size_t(a)];
            c[j] = s * r[j];
          }
        }
      }
    });

    // 1b. Own reach top-down (when kReachWeighted).
    if (track_own) {
      const float inv_nb = chance_nb > 0 ? (1.0f / float(chance_nb)) : 1.0f;
      pool_->parallel_for(0, size_t(nb) * ttiles, 1, [&](size_t item, int) {
        const int b = int(item / ttiles), i0 = int(item % ttiles) * kTile, i1 = std::min(nt, i0 + kTile);
        const int board = b0 + b;
        const uint32_t* bids = trav_bcache.empty() ? nullptr : (trav_bcache.data() + size_t(board) * size_t(nt));
        float* w0 = own_of(b, plan.root);
        if (chance_nb > 0) {
          const BoardInstance& bi = boards_[size_t(si)][size_t(board)];
          const CardMask dealt_bit = card_bit(bi.cards[size_t(bi.num_cards - 1)]);
          const auto& masks = hands_[size_t(trav)].masks;
          for (int i = i0; i < i1; ++i) w0[i] = (masks[size_t(i)] & dealt_bit) ? 0.f : own_root[i] * inv_nb;
        } else {
          std::copy(own_root + i0, own_root + i1, w0 + i0);
        }
        for (uint32_t node : plan.order) {
          const TreeNode& nd = tree_->node(node);
          if (nd.kind != NodeKind::kDecision || nd.player != trav) continue;
          const int k = nd.num_children;
          const float* sig = core.cur_sigma.data() + core.tables.base[node];
          const float* __restrict r = own_of(b, node);
          float* dst = own_of(b, tree_->children(node)[0]);
          for (int a = 0; a < k; ++a) {
            float* __restrict c = dst + size_t(a) * row;
            for (int i = i0; i < i1; ++i) {
              const uint32_t bk = bids[i];
              c[i] = bk == kNoTiedBucket ? 0.f : r[i] * sig[size_t(bk) * size_t(k) + size_t(a)];
            }
          }
        }
      });
    }

    // 2. Terminals in one backend call.
    if (plan.terms > 0) {
      const auto t0 = std::chrono::steady_clock::now();
      of_tasks_.clear();
      for (int b = 0; b < nb; ++b) {
        const int board = b0 + b;
        const CardMask bm = board_mask(Street::kRiver, board);
        for (int t = 0; t < plan.terms; ++t) {
          const uint32_t node = plan.terminals[size_t(t)];
          OmahaTerminalTask k;
          k.reach_off = uint64_t(size_t(b) * rblock + size_t(orow[node]) * row);
          k.out_off = uint64_t(size_t(b) * tblock + size_t(t) * row);
          k.board = bm;
          k.payoff = payoff_[size_t(trav)][node];
          if (tree_->node(node).kind == NodeKind::kShowdown) {
            k.kind = kOmahaShowdown;
            k.river = uint32_t(river_unique_[size_t(board)]);
            k.rake_pay = rake_pay_[node];
          }
          of_tasks_.push_back(k);
        }
      }
      offload_->evaluate(trav, R, size_t(nb) * rblock, T, size_t(nb) * tblock, of_tasks_);
      stats.offload_s += seconds_since(t0);
    }

    // 3a. Bottom-up values (parallel over boards x hand tiles).
    if (plan.decs > 0) {
      pool_->parallel_for(0, size_t(nb) * ttiles, 1, [&](size_t item, int) {
        const int b = int(item / ttiles), i0 = int(item % ttiles) * kTile, i1 = std::min(nt, i0 + kTile);
        const int board = b0 + b;
        const uint32_t* bids = trav_bcache.empty() ? nullptr : (trav_bcache.data() + size_t(board) * size_t(nt));
        for (auto it = plan.order.rbegin(); it != plan.order.rend(); ++it) {
          const uint32_t node = *it;
          const TreeNode& nd = tree_->node(node);
          if (nd.kind != NodeKind::kDecision) continue;
          const int k = nd.num_children;
          const auto kids = tree_->children(node);
          float* __restrict out = out_of(b, node);
          if (nd.player != trav) {
            const float* __restrict c0 = out_of(b, kids[0]);
            for (int i = i0; i < i1; ++i) out[i] = c0[i];
            for (int a = 1; a < k; ++a) {
              const float* __restrict c = out_of(b, kids[size_t(a)]);
              for (int i = i0; i < i1; ++i) out[i] += c[i];
            }
            continue;
          }
          const float* sig = core.cur_sigma.data() + core.tables.base[node];
          const float uniform = 1.0f / float(k);
          for (int a = 0; a < k; ++a) {
            const float* __restrict c = out_of(b, kids[size_t(a)]);
            if (a == 0) {
              for (int i = i0; i < i1; ++i) {
                const uint32_t bk = bids[i];
                const float sg = bk == kNoTiedBucket ? uniform : sig[size_t(bk) * size_t(k) + size_t(a)];
                out[i] = sg * c[i];
              }
            } else {
              for (int i = i0; i < i1; ++i) {
                const uint32_t bk = bids[i];
                const float sg = bk == kNoTiedBucket ? uniform : sig[size_t(bk) * size_t(k) + size_t(a)];
                out[i] += sg * c[i];
              }
            }
          }
        }
      });
    }

    // 3b. Deterministic regret & own-reach scatter-add (parallel over disjoint template decision nodes of trav).
    if (accumulate && !plan.trav_decs[size_t(trav)].empty()) {
      const auto& decs = plan.trav_decs[size_t(trav)];
      auto scatter_node = [&](size_t di, int) {
        const uint32_t node = decs[di];
        const int k = tree_->node(node).num_children;
        const auto kids = tree_->children(node);
        const size_t base = core.tables.base[node];
        const size_t ib = core.infoset_base[node];
        for (int b = 0; b < nb; ++b) {
          const int board = b0 + b;
          double* dst_acc = direct_acc;
          double* dst_reach = direct_reach;
          if (chunk_acc) {
            // Map board to exact same deterministic chunk id as CPU walk.
            const int rel = board - chance_b0;
            int cid = 0;
            for (int c = 0; c < chunks; ++c) {
              const int c_end = int(int64_t(chance_nb) * int64_t(c + 1) / chunks);
              if (rel < c_end) {
                cid = c;
                break;
              }
            }
            dst_acc = (*chunk_acc)[size_t(cid)].data();
            dst_reach = track_own ? (*chunk_reach)[size_t(cid)].data() : nullptr;
          }
          const uint32_t* bids = trav_bcache.empty() ? nullptr : (trav_bcache.data() + size_t(board) * size_t(nt));
          const float* out = out_of(b, node);
          for (int a = 0; a < k; ++a) {
            const float* q = out_of(b, kids[size_t(a)]);
            for (int i = 0; i < nt; ++i) {
              const uint32_t bk = bids[i];
              if (bk == kNoTiedBucket) continue;
              const float diff = q[i] - out[i];
              dst_acc[base + size_t(bk) * size_t(k) + size_t(a)] += weight * double(diff);
            }
          }
          if (track_own && dst_reach) {
            const float* wr = own_of(b, node);
            for (int i = 0; i < nt; ++i) {
              const uint32_t bk = bids[i];
              if (bk == kNoTiedBucket) continue;
              dst_reach[ib + bk] += weight * double(wr[i]);
            }
          }
        }
      };
      if (pool_->num_threads() > 1 && decs.size() > 1)
        pool_->parallel_for(0, decs.size(), 1, scatter_node);
      else
        for (size_t di = 0; di < decs.size(); ++di) scatter_node(di, 0);
    }
  }

  // ---- Depth-first streaming walk ----
  void walk(uint32_t node, int board, int trav, const float* opp_reach, const float* own_reach, float* out, Worker& w,
            TiedCore& core, bool accumulate, bool track_own, double weight, double* acc_dst, double* reach_dst,
            bool top, OmahaTiedStats& stats) {
    const TreeNode& n = tree_->node(node);
    switch (n.kind) {
      case NodeKind::kDecision:
        decision(node, board, trav, opp_reach, own_reach, out, w, core, accumulate, track_own, weight, acc_dst,
                 reach_dst, top, stats);
        return;
      case NodeKind::kChance:
        chance(node, board, trav, opp_reach, own_reach, out, w, core, accumulate, track_own, weight, acc_dst,
               reach_dst, top, stats);
        return;
      case NodeKind::kFold:
      case NodeKind::kShowdown:
        if (offloads_) {
          offload_terminal(node, board, trav, opp_reach, out, stats);
          return;
        }
        if (opts_.batch_terminals) {
          const TerminalTask task{opp_reach, out, payoff_[size_t(trav)][node], rake_pay_[node],
                                  n.kind == NodeKind::kShowdown};
          eval_terminal_batch(n.street, board, trav, {&task, 1}, w);
          return;
        }
        eval_terminal(node, board, trav, opp_reach, out, w);
        return;
    }
  }

  void decision(uint32_t node, int board, int trav, const float* opp_reach, const float* own_reach, float* out,
                Worker& w, TiedCore& core, bool accumulate, bool track_own, double weight, double* acc_dst,
                double* reach_dst, bool top, OmahaTiedStats& stats) {
    const TreeNode& n = tree_->node(node);
    const int k = n.num_children, d = n.depth;
    const int nt = hands_[size_t(trav)].size(), no = hands_[size_t(1 - trav)].size();
    const auto kids = tree_->children(node);
    const size_t row = size_t(row_);
    float* sigma = w.sigma_row(d);
    float* cfv = w.cfv_row(d);
    const float* sig_tbl = core.cur_sigma.data() + core.tables.base[node];
    const float uniform = 1.0f / float(k);

    const bool river_root_par =
        !offloads_ && top && shape_.first_chance_depth < 0 && d == 0 && pool_->num_threads() > 1 && k > 1;

    if (n.player == trav) {
      const uint32_t* bids = buckets_for(trav, n.street, board, core.tables, w);
      for (int a = 0; a < k; ++a) {
        float* __restrict sg = sigma + size_t(a) * row;
        for (int i = 0; i < nt; ++i) {
          const uint32_t bk = bids[i];
          sg[i] = bk == kNoTiedBucket ? uniform : sig_tbl[size_t(bk) * size_t(k) + size_t(a)];
        }
      }

      if (river_root_par) {
        if (track_own) {
          for (int a = 0; a < k; ++a) {
            const float* __restrict sg = sigma + size_t(a) * row;
            float* __restrict wo = root_own_.data() + size_t(a) * row;
            for (int i = 0; i < nt; ++i) wo[i] = bids[i] == kNoTiedBucket ? 0.f : own_reach[i] * sg[i];
          }
        }
        pool_->parallel_for(0, size_t(k), 1, [&](size_t a, int wi) {
          // Distinct children of root have disjoint template node sets -> zero write conflict on acc_dst/reach_dst!
          walk(kids[a], board, trav, opp_reach, track_own ? root_own_.data() + a * row : nullptr,
               slots_.data() + a * row, *workers_[size_t(wi)], core, accumulate, track_own, weight, acc_dst, reach_dst,
               false, stats);
        });
        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * row;
          const float* __restrict c = slots_.data() + size_t(a) * row;
          if (a == 0) {
            for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
          } else {
            for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
          }
        }
        if (accumulate) {
          const size_t base = core.tables.base[node];
          for (int a = 0; a < k; ++a) {
            const float* __restrict q = slots_.data() + size_t(a) * row;
            for (int i = 0; i < nt; ++i) {
              const uint32_t bk = bids[i];
              if (bk == kNoTiedBucket) continue;
              const float diff = q[i] - out[i];
              acc_dst[base + size_t(bk) * size_t(k) + size_t(a)] += weight * double(diff);
            }
          }
          if (track_own && reach_dst) {
            const size_t ib = core.infoset_base[node];
            for (int i = 0; i < nt; ++i) {
              const uint32_t bk = bids[i];
              if (bk == kNoTiedBucket) continue;
              reach_dst[ib + bk] += weight * double(own_reach[i]);
            }
          }
        }
        return;
      }

      if (opts_.batch_terminals && !offloads_) {
        w.tasks.clear();
        for (int a = 0; a < k; ++a) {
          const uint32_t c = kids[size_t(a)];
          if (tree_->is_terminal(c))
            w.tasks.push_back({opp_reach, cfv + size_t(a) * row, payoff_[size_t(trav)][c], rake_pay_[c],
                               tree_->node(c).kind == NodeKind::kShowdown});
        }
        if (!w.tasks.empty()) eval_terminal_batch(n.street, board, trav, w.tasks, w);
        float* child_own = track_own ? w.own_row(d) : nullptr;
        for (int a = 0; a < k; ++a) {
          if (tree_->is_terminal(kids[size_t(a)])) continue;
          if (track_own) {
            const float* __restrict sg = sigma + size_t(a) * row;
            for (int i = 0; i < nt; ++i) child_own[i] = bids[i] == kNoTiedBucket ? 0.f : own_reach[i] * sg[i];
          }
          walk(kids[size_t(a)], board, trav, opp_reach, child_own, cfv + size_t(a) * row, w, core, accumulate,
               track_own, weight, acc_dst, reach_dst, top, stats);
        }
      } else {
        float* child_own = track_own ? w.own_row(d) : nullptr;
        for (int a = 0; a < k; ++a) {
          if (track_own && !tree_->is_terminal(kids[size_t(a)])) {
            const float* __restrict sg = sigma + size_t(a) * row;
            for (int i = 0; i < nt; ++i) child_own[i] = bids[i] == kNoTiedBucket ? 0.f : own_reach[i] * sg[i];
          }
          walk(kids[size_t(a)], board, trav, opp_reach, child_own, cfv + size_t(a) * row, w, core, accumulate,
               track_own, weight, acc_dst, reach_dst, top, stats);
        }
      }

      for (int a = 0; a < k; ++a) {
        const float* __restrict sg = sigma + size_t(a) * row;
        const float* __restrict c = cfv + size_t(a) * row;
        if (a == 0) {
          for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
        } else {
          for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
        }
      }
      if (accumulate) {
        const size_t base = core.tables.base[node];
        for (int a = 0; a < k; ++a) {
          const float* __restrict q = cfv + size_t(a) * row;
          for (int i = 0; i < nt; ++i) {
            const uint32_t bk = bids[i];
            if (bk == kNoTiedBucket) continue;
            const float diff = q[i] - out[i];
            acc_dst[base + size_t(bk) * size_t(k) + size_t(a)] += weight * double(diff);
          }
        }
        if (track_own && reach_dst) {
          const size_t ib = core.infoset_base[node];
          for (int i = 0; i < nt; ++i) {
            const uint32_t bk = bids[i];
            if (bk == kNoTiedBucket) continue;
            reach_dst[ib + bk] += weight * double(own_reach[i]);
          }
        }
      }
      return;
    }

    // Opponent decision node.
    const uint32_t* bids = buckets_for(1 - trav, n.street, board, core.tables, w);
    for (int a = 0; a < k; ++a) {
      float* __restrict sg = sigma + size_t(a) * row;
      for (int j = 0; j < no; ++j) {
        const uint32_t bk = bids[j];
        sg[j] = bk == kNoTiedBucket ? uniform : sig_tbl[size_t(bk) * size_t(k) + size_t(a)];
      }
    }

    if (river_root_par) {
      for (int a = 0; a < k; ++a) {
        const float* __restrict sg = sigma + size_t(a) * row;
        float* __restrict cr = root_creach_.data() + size_t(a) * row;
        for (int j = 0; j < no; ++j) cr[j] = sg[j] * opp_reach[j];
      }
      pool_->parallel_for(0, size_t(k), 1, [&](size_t a, int wi) {
        walk(kids[a], board, trav, root_creach_.data() + a * row, own_reach, slots_.data() + a * row,
             *workers_[size_t(wi)], core, accumulate, track_own, weight, acc_dst, reach_dst, false, stats);
      });
      std::copy(slots_.data(), slots_.data() + nt, out);
      for (int a = 1; a < k; ++a) {
        const float* __restrict c = slots_.data() + size_t(a) * row;
        for (int i = 0; i < nt; ++i) out[i] += c[i];
      }
      return;
    }

    bool batch = false;
    if (opts_.batch_terminals && !offloads_)
      for (int a = 0; a < k; ++a) batch = batch || tree_->is_terminal(kids[size_t(a)]);
    if (batch) {
      for (int a = 0; a < k; ++a) {
        float* __restrict s = sigma + size_t(a) * row;
        for (int j = 0; j < no; ++j) s[j] = s[j] * opp_reach[j];
      }
      w.tasks.clear();
      for (int a = 0; a < k; ++a) {
        const uint32_t c = kids[size_t(a)];
        if (tree_->is_terminal(c))
          w.tasks.push_back({sigma + size_t(a) * row, a == 0 ? out : cfv + size_t(a) * row, payoff_[size_t(trav)][c],
                             rake_pay_[c], tree_->node(c).kind == NodeKind::kShowdown});
      }
      eval_terminal_batch(n.street, board, trav, w.tasks, w);
      for (int a = 0; a < k; ++a) {
        const uint32_t c = kids[size_t(a)];
        if (a == 0) {
          if (!tree_->is_terminal(c))
            walk(c, board, trav, sigma, own_reach, out, w, core, accumulate, track_own, weight, acc_dst, reach_dst,
                 top, stats);
        } else {
          float* cv = cfv + size_t(a) * row;
          if (!tree_->is_terminal(c))
            walk(c, board, trav, sigma + size_t(a) * row, own_reach, cv, w, core, accumulate, track_own, weight,
                 acc_dst, reach_dst, top, stats);
          for (int i = 0; i < nt; ++i) out[i] += cv[i];
        }
      }
      return;
    }

    float* __restrict cr = w.creach_row(d);
    for (int a = 0; a < k; ++a) {
      const float* __restrict s = sigma + size_t(a) * row;
      for (int j = 0; j < no; ++j) cr[j] = s[j] * opp_reach[j];
      if (a == 0) {
        walk(kids[0], board, trav, cr, own_reach, out, w, core, accumulate, track_own, weight, acc_dst, reach_dst, top,
             stats);
      } else {
        float* c = cfv;
        walk(kids[size_t(a)], board, trav, cr, own_reach, c, w, core, accumulate, track_own, weight, acc_dst, reach_dst,
             top, stats);
        for (int i = 0; i < nt; ++i) out[i] += c[i];
      }
    }
  }

  void chance(uint32_t node, int board, int trav, const float* opp_reach, const float* own_reach, float* out, Worker& w,
              TiedCore& core, bool accumulate, bool track_own, double weight, double* acc_dst, double* reach_dst,
              bool top, OmahaTiedStats& stats) {
    const TreeNode& n = tree_->node(node);
    const Street s = n.street;
    const Street next_st = Street(street_index(s) + 1);
    const int d = n.depth;
    const uint32_t child = tree_->children(node)[0];
    const int nt = hands_[size_t(trav)].size(), no = hands_[size_t(1 - trav)].size();
    const int K = hands_[0].k;
    const float scale = 1.0f / float(kNumCards - (3 + street_index(s)) - 2 * K);
    float* __restrict cr = w.creach_row(d);
    for (int j = 0; j < no; ++j) cr[j] = opp_reach[j] * scale;
    double* __restrict acc = w.acc_row(d);
    std::fill(acc, acc + nt, 0.0);
    const auto [b0, b1] = child_boards(s, board);
    const int nb = b1 - b0;
    const size_t row = size_t(row_);

    // Deterministic chunk count (independent of thread count!) for bitwise thread-count & offload parity.
    const int chunks = top ? deterministic_chunk_count(nb, core.tables.size) : 1;
    if (top && accumulate) {
      if (int(chunk_acc_.size()) < chunks) chunk_acc_.resize(size_t(chunks));
      for (int c = 0; c < chunks; ++c) chunk_acc_[size_t(c)].assign(core.tables.size, 0.0);
      if (track_own) {
        if (int(chunk_reach_.size()) < chunks) chunk_reach_.resize(size_t(chunks));
        for (int c = 0; c < chunks; ++c) chunk_reach_[size_t(c)].assign(core.total_infosets, 0.0);
      }
    }

    if (top && offloads_ && offload_plan_of_[node] >= 0) {
      const TiedOffloadPlan& plan = offload_plans_[size_t(offload_plan_of_[node])];
      const bool dec = tree_->node(plan.root).kind == NodeKind::kDecision;
      const size_t dblock = size_t(std::max(plan.decs, 1)) * row;
      const size_t tblock = size_t(std::max(plan.terms, 1)) * row;
      const int batch_sz = std::max(1, opts_.offload_boards);
      for (int c0 = b0; c0 < b1; c0 += batch_sz) {
        const int cur_nb = std::min(batch_sz, b1 - c0);
        offload_batch(plan, trav, c0, cur_nb, cr, own_reach, core, accumulate, track_own, weight,
                      accumulate ? &chunk_acc_ : nullptr, (accumulate && track_own) ? &chunk_reach_ : nullptr, b0, nb,
                      chunks, nullptr, nullptr, stats);
        const float* T = offload_->host_rows(1, size_t(cur_nb) * tblock);
        for (int b = 0; b < cur_nb; ++b) {
          const float* v = dec ? of_dec_.data() + size_t(b) * dblock + size_t(plan.out[plan.root]) * row
                               : T + size_t(b) * tblock + size_t(plan.out[plan.root]) * row;
          for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
        }
      }
    } else if (top) {
      const float inv_nb = nb > 0 ? (1.0f / float(nb)) : 0.f;
      const auto& tmasks = hands_[size_t(trav)].masks;
      const bool par = pool_->num_threads() > 1 && chunks > 1;
      auto run_chunk = [&](size_t ci, int wi) {
        Worker& wk = *workers_[size_t(wi)];
        const int cb0 = b0 + int(int64_t(nb) * int64_t(ci) / chunks);
        const int cb1 = b0 + int(int64_t(nb) * int64_t(ci + 1) / chunks);
        double* c_acc = accumulate ? chunk_acc_[ci].data() : nullptr;
        double* c_reach = (accumulate && track_own) ? chunk_reach_[ci].data() : nullptr;
        std::vector<float> local_own;
        if (track_own) local_own.resize(size_t(nt));
        for (int cb = cb0; cb < cb1; ++cb) {
          if (track_own) {
            const BoardInstance& bi = boards_[size_t(street_index(next_st))][size_t(cb)];
            const CardMask dealt_bit = card_bit(bi.cards[size_t(bi.num_cards - 1)]);
            for (int i = 0; i < nt; ++i)
              local_own[size_t(i)] = (tmasks[size_t(i)] & dealt_bit) ? 0.f : own_reach[i] * inv_nb;
          }
          float* dst = par ? (slots_.data() + size_t(cb - b0) * row) : wk.cfv_row(d);
          walk(child, cb, trav, cr, track_own ? local_own.data() : nullptr, dst, wk, core, accumulate, track_own,
               weight, c_acc, c_reach, false, stats);
          if (!par) {
            for (int i = 0; i < nt; ++i) acc[i] += double(dst[i]);
          }
        }
      };
      if (par) {
        pool_->parallel_for(0, size_t(chunks), 1, run_chunk);
        for (int cb = b0; cb < b1; ++cb) {
          const float* v = slots_.data() + size_t(cb - b0) * row;
          for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
        }
      } else {
        for (int ci = 0; ci < chunks; ++ci) run_chunk(size_t(ci), 0);
      }
    } else {
      const float inv_nb = nb > 0 ? (1.0f / float(nb)) : 0.f;
      const auto& tmasks = hands_[size_t(trav)].masks;
      float* v = w.cfv_row(d);
      float* child_own = track_own ? w.own_row(d) : nullptr;
      for (int cb = b0; cb < b1; ++cb) {
        if (track_own) {
          const BoardInstance& bi = boards_[size_t(street_index(next_st))][size_t(cb)];
          const CardMask dealt_bit = card_bit(bi.cards[size_t(bi.num_cards - 1)]);
          for (int i = 0; i < nt; ++i)
            child_own[i] = (tmasks[size_t(i)] & dealt_bit) ? 0.f : own_reach[i] * inv_nb;
        }
        walk(child, cb, trav, cr, child_own, v, w, core, accumulate, track_own, weight, acc_dst, reach_dst, false,
             stats);
        for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
      }
    }

    if (top && accumulate) {
      // Reduce chunks in fixed order 0..chunks-1 into acc_dst / reach_dst.
      for (uint32_t ni : core.nodes_of[size_t(trav)]) {
        if (tree_->node(ni).street == s) continue;  // nodes above this chance node weren't written in chunks
        const size_t base = core.tables.base[ni];
        const size_t len = size_t(core.tables.buckets[ni]) * size_t(core.tables.actions[ni]);
        for (int c = 0; c < chunks; ++c) {
          const double* src = chunk_acc_[size_t(c)].data() + base;
          for (size_t j = 0; j < len; ++j) acc_dst[base + j] += src[j];
        }
        if (track_own && reach_dst) {
          const size_t ib = core.infoset_base[ni];
          const size_t nbk = size_t(core.tables.buckets[ni]);
          for (int c = 0; c < chunks; ++c) {
            const double* src = chunk_reach_[size_t(c)].data() + ib;
            for (size_t j = 0; j < nbk; ++j) reach_dst[ib + j] += src[j];
          }
        }
      }
    }

    for (int i = 0; i < nt; ++i) out[i] = float(acc[i]);
  }

  void traverse(int trav, TiedCore& core, bool accumulate, double weight, OmahaTiedStats& stats) {
    const bool track_own = accumulate && (opts_.average_mode == TiedAverageMode::kReachWeighted);
    const float* opp_r = root_reach_[size_t(1 - trav)].data();
    const float* own_r = track_own ? root_reach_[size_t(trav)].data() : nullptr;

    if (offloads_ && shape_.first_chance_depth < 0) {
      const TiedOffloadPlan& plan = offload_plans_[0];
      offload_batch(plan, trav, 0, 1, opp_r, own_r, core, accumulate, track_own, weight, nullptr, nullptr, 0, 0, 1,
                    accumulate ? core.acc.data() : nullptr, track_own ? core.reach_acc.data() : nullptr, stats);
      const size_t row = size_t(row_);
      const bool dec = tree_->node(plan.root).kind == NodeKind::kDecision;
      const float* v = dec ? of_dec_.data() + size_t(plan.out[plan.root]) * row
                           : offload_->host_rows(1, size_t(std::max(plan.terms, 1)) * row) +
                                 size_t(plan.out[plan.root]) * row;
      std::copy(v, v + hands_[size_t(trav)].size(), root_cfv_[size_t(trav)].begin());
      return;
    }

    walk(0, 0, trav, opp_r, own_r, root_cfv_[size_t(trav)].data(), *workers_[0], core, accumulate, track_own, weight,
         accumulate ? core.acc.data() : nullptr, track_own ? core.reach_acc.data() : nullptr, true, stats);
  }

  size_t memory_bytes() const {
    size_t b = (slots_.size() + root_creach_.size() + root_own_.size() + of_dec_.size() + of_own_.size()) *
                   sizeof(float) +
               of_tasks_.capacity() * sizeof(OmahaTerminalTask);
    for (const auto& w : workers_) {
      b += w->buf.size() * sizeof(float) + w->dbuf.size() * sizeof(double) + w->ts.bytes();
      if (w->stream_ranks) b += w->stream_ranks->memory_bytes();
    }
    for (const auto& v : chunk_acc_) b += v.capacity() * sizeof(double);
    for (const auto& v : chunk_reach_) b += v.capacity() * sizeof(double);
    for (const auto& p : bucket_cache_)
      for (const auto& s : p) b += s.size() * sizeof(uint32_t);
    b += subsets_->memory_bytes();
    if (ranks_) b += ranks_->memory_bytes();
    if (offload_) b += offload_->host_bytes();
    return b;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Identity bucket helper
// ---------------------------------------------------------------------------

OmahaBucketFn make_identity_omaha_buckets(const ActionTree& tree, std::span<const Card> root_board,
                                          const std::array<HandSet, 2>& hands,
                                          std::array<uint32_t, kNumStreets>& out_num_buckets) {
  const int s0 = street_index(tree.config().initial_street);
  const int nb0 = int(root_board.size());
  if (nb0 != 3 + s0) bad_tied("make_identity_omaha_buckets: board size mismatch");

  std::array<std::vector<BoardInstance>, kNumStreets> boards;
  {
    BoardInstance bi;
    for (int i = 0; i < nb0; ++i) bi.cards[size_t(i)] = root_board[size_t(i)];
    bi.num_cards = uint8_t(nb0);
    boards[size_t(s0)].push_back(bi);
  }
  for (int s = s0; s + 1 < kNumStreets; ++s) {
    for (size_t b = 0; b < boards[size_t(s)].size(); ++b) {
      const BoardInstance& pb = boards[size_t(s)][b];
      CardMask m = 0;
      for (int i = 0; i < pb.num_cards; ++i) m |= card_bit(pb.cards[size_t(i)]);
      for (int c = 0; c < kNumCards; ++c) {
        if (m & card_bit(Card(c))) continue;
        BoardInstance ch = pb;
        ch.cards[pb.num_cards] = Card(c);
        ch.num_cards = uint8_t(pb.num_cards + 1);
        boards[size_t(s + 1)].push_back(ch);
      }
    }
  }

  const uint32_t w = uint32_t(std::max(hands[0].size(), hands[1].size()));
  out_num_buckets = {};
  auto board_map = std::make_shared<std::array<std::unordered_map<uint64_t, uint32_t>, kNumStreets>>();
  for (int si = 0; si < kNumStreets; ++si) {
    const uint32_t nb = uint32_t(boards[size_t(si)].size());
    out_num_buckets[size_t(si)] = std::max(1u, nb * w);
    (*board_map)[size_t(si)].reserve(size_t(nb) * 2 + 1);
    for (uint32_t b = 0; b < nb; ++b) {
      const BoardInstance& bi = boards[size_t(si)][b];
      const uint64_t key = pack_board_key({bi.cards.data(), size_t(bi.num_cards)});
      (*board_map)[size_t(si)].emplace(key, b);
    }
  }

  return [board_map, w](Street street, std::span<const Card> board, const HandSet& hs, uint32_t* out) {
    const auto& map = (*board_map)[size_t(street_index(street))];
    const auto it = map.find(pack_board_key(board));
    if (it == map.end()) throw std::out_of_range("make_identity_omaha_buckets: unknown board");
    const uint32_t base = it->second * w;
    CardMask bm = 0;
    for (Card c : board) bm |= card_bit(c);
    for (int i = 0; i < hs.size(); ++i)
      out[i] = (hs.masks[size_t(i)] & bm) ? kNoTiedBucket : (base + uint32_t(i));
  };
}

// ---------------------------------------------------------------------------
// OmahaTiedSolver
// ---------------------------------------------------------------------------

struct OmahaTiedSolver::Impl {
  const ActionTree* tree = nullptr;
  Variant variant = Variant::kPlo4;
  OmahaTiedOptions opts;
  OmahaBucketFn bucket_fn;
  std::unique_ptr<ThreadPool> pool;
  TiedCore core;
  std::unique_ptr<BoardEngine> engine;
  OmahaTiedStats stats;

  Impl(const ActionTree& t, std::vector<Card> board, std::array<HandSet, 2> hands, Variant var,
       std::array<uint32_t, kNumStreets> num_buckets, OmahaBucketFn fn, OmahaTiedOptions o)
      : tree(&t), variant(var), opts(std::move(o)), bucket_fn(std::move(fn)), core(t, num_buckets) {
    const auto t0 = std::chrono::steady_clock::now();
    const TiedShape sh = compute_tied_shape(t);
    const int req = opts.num_threads > 0 ? opts.num_threads : default_thread_count();
    const int threads = opts.terminals ? std::max(1, req) : std::clamp(req, 1, sh.par_width);
    ThreadPoolOptions po;
    po.num_threads = threads;
    po.qos = opts.qos;
    pool = std::make_unique<ThreadPool>(po);
    engine = std::make_unique<BoardEngine>(t, std::move(board), std::move(hands), var, core.tables, bucket_fn, opts,
                                           pool.get());
    stats.build_s += seconds_since(t0);
    ++stats.builds;
  }
};

OmahaTiedSolver::OmahaTiedSolver(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands,
                                 Variant variant, std::array<uint32_t, kNumStreets> num_buckets,
                                 OmahaBucketFn bucket_fn, OmahaTiedOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), variant, num_buckets, std::move(bucket_fn),
                                   std::move(opts))) {}

OmahaTiedSolver::~OmahaTiedSolver() = default;

void OmahaTiedSolver::begin_iteration() {
  if (impl_->core.in_iteration) throw std::logic_error("OmahaTiedSolver::begin_iteration: already in iteration");
  impl_->core.df = discount_factors(impl_->opts.dcfr, impl_->core.iteration);
  impl_->core.in_iteration = true;
}

void OmahaTiedSolver::train_player(int p) {
  if (p < 0 || p > 1) bad_tied("train_player: player must be 0 or 1");
  if (!impl_->core.in_iteration) throw std::logic_error("OmahaTiedSolver::train_player: call begin_iteration first");
  impl_->core.refresh_sigma(0);
  impl_->core.refresh_sigma(1);
  impl_->core.zero_acc(p);
  const auto t0 = std::chrono::steady_clock::now();
  impl_->engine->traverse(p, impl_->core, /*accumulate=*/true, /*weight=*/1.0, impl_->stats);
  impl_->stats.traverse_s += seconds_since(t0);
  if (p == 0) ++impl_->stats.member_traversals;
  const auto t1 = std::chrono::steady_clock::now();
  impl_->core.apply(p, impl_->opts);
  impl_->stats.apply_s += seconds_since(t1);
}

void OmahaTiedSolver::end_iteration() {
  if (!impl_->core.in_iteration) throw std::logic_error("OmahaTiedSolver::end_iteration: not in iteration");
  ++impl_->core.iteration;
  impl_->core.in_iteration = false;
}

void OmahaTiedSolver::iterate(int n) {
  for (int i = 0; i < n; ++i) {
    begin_iteration();
    train_player(0);
    train_player(1);
    end_iteration();
  }
}

void OmahaTiedSolver::evaluate_player(int p) {
  if (p < 0 || p > 1) bad_tied("evaluate_player: player must be 0 or 1");
  impl_->core.refresh_sigma(0);
  impl_->core.refresh_sigma(1);
  const auto t0 = std::chrono::steady_clock::now();
  impl_->engine->traverse(p, impl_->core, /*accumulate=*/false, /*weight=*/1.0, impl_->stats);
  impl_->stats.traverse_s += seconds_since(t0);
}

uint32_t OmahaTiedSolver::iterations() const { return impl_->core.iteration; }

void OmahaTiedSolver::set_root_reach(int q, std::span<const float> reach) { impl_->engine->set_root_reach(q, reach); }

std::span<const float> OmahaTiedSolver::root_cfv(int p) const {
  if (p < 0 || p > 1) bad_tied("root_cfv: player must be 0 or 1");
  return impl_->engine->root_cfv_[size_t(p)];
}

OmahaStrategyProvider OmahaTiedSolver::average_strategy_provider() const {
  return make_tied_strategy_provider(*impl_->tree, impl_->engine->hands_, impl_->core.tables, impl_->core.C,
                                     /*is_cumulative=*/true, impl_->bucket_fn);
}

OmahaStrategyProvider OmahaTiedSolver::current_strategy_provider() const {
  // Build normalized current strategy table from R.
  std::vector<double> cur(impl_->core.tables.size, 0.0);
  for (uint32_t n = 0; n < impl_->tree->size(); ++n) {
    const int k = impl_->core.tables.actions[n];
    if (k == 0) continue;
    const uint32_t nb = impl_->core.tables.buckets[n];
    const size_t base = impl_->core.tables.base[n];
    for (uint32_t b = 0; b < nb; ++b) {
      const size_t off = base + size_t(b) * size_t(k);
      double sum = 0.0;
      for (int a = 0; a < k; ++a) {
        const double v = impl_->core.R[off + size_t(a)];
        if (v > 0.0) {
          cur[off + size_t(a)] = v;
          sum += v;
        }
      }
      if (sum > 0.0) {
        for (int a = 0; a < k; ++a) cur[off + size_t(a)] /= sum;
      } else {
        for (int a = 0; a < k; ++a) cur[off + size_t(a)] = 1.0 / double(k);
      }
    }
  }
  return make_tied_strategy_provider(*impl_->tree, impl_->engine->hands_, impl_->core.tables, cur,
                                     /*is_cumulative=*/false, impl_->bucket_fn);
}

OmahaBrResult OmahaTiedSolver::evaluate_exact(bool compute_ev) const {
  OmahaStreamingBrOptions bo;
  bo.num_threads = impl_->pool->num_threads();
  bo.qos = impl_->opts.qos;
  bo.batch_terminals = impl_->opts.batch_terminals;
  bo.max_rank_table_bytes = impl_->opts.max_rank_table_bytes;
  OmahaStreamingBr br(*impl_->tree, impl_->engine->root_board_, impl_->engine->hands_, impl_->variant, bo);
  return br.evaluate(average_strategy_provider(), compute_ev);
}

double OmahaTiedSolver::exploitability() const { return evaluate_exact(false).exploitability; }
double OmahaTiedSolver::exploitability_pct() const { return evaluate_exact(false).exploitability_pct; }
const ActionTree& OmahaTiedSolver::tree() const { return *impl_->tree; }
const HandSet& OmahaTiedSolver::hands(int p) const { return impl_->engine->hands_[size_t(p)]; }
double OmahaTiedSolver::num_combinations() const { return impl_->engine->num_combinations_; }
const TiedTables& OmahaTiedSolver::tables() const { return impl_->core.tables; }
const std::vector<double>& OmahaTiedSolver::regrets() const { return impl_->core.R; }
const std::vector<double>& OmahaTiedSolver::cumulative() const { return impl_->core.C; }
std::vector<double> OmahaTiedSolver::average_strategy(uint32_t node, uint32_t bucket) const {
  return impl_->core.average_strategy(node, bucket);
}
std::vector<double> OmahaTiedSolver::current_strategy(uint32_t node, uint32_t bucket) const {
  return impl_->core.current_strategy(node, bucket);
}
const OmahaTiedStats& OmahaTiedSolver::stats() const { return impl_->stats; }
size_t OmahaTiedSolver::memory_bytes() const { return impl_->core.table_bytes() + impl_->engine->memory_bytes(); }

// ---------------------------------------------------------------------------
// OmahaTiedTrainer (multi-member with flop sampling & LRU residency cap)
// ---------------------------------------------------------------------------

struct OmahaTiedTrainer::Impl {
  const ActionTree* tree = nullptr;
  Variant variant = Variant::kPlo4;
  OmahaTiedOptions opts;
  OmahaTiedOptions engine_opts;
  MemberFactory make_member;
  OmahaBucketFn bucket_fn;
  std::vector<double> weights;  // normalized
  std::unique_ptr<ThreadPool> pool;
  TiedCore core;
  OmahaTiedStats stats;

  // LRU residency table.
  int resident_cap = 0;
  uint64_t lru_clock = 0;
  std::vector<std::unique_ptr<BoardEngine>> engines;
  std::vector<uint64_t> last_used;

  // Current iteration's drawn (member, weight) pairs and last iteration's drawn member indices.
  std::vector<std::pair<int, double>> active;
  std::vector<int> draw;

  Impl(const ActionTree& t, Variant var, std::vector<double> w, MemberFactory factory,
       std::array<uint32_t, kNumStreets> num_buckets, OmahaBucketFn fn, OmahaTiedOptions o)
      : tree(&t),
        variant(var),
        opts(std::move(o)),
        make_member(std::move(factory)),
        bucket_fn(std::move(fn)),
        weights(std::move(w)),
        core(t, num_buckets) {
    if (weights.empty()) bad_tied("OmahaTiedTrainer: empty weights");
    if (!make_member) bad_tied("OmahaTiedTrainer: empty MemberFactory");
    double wsum = 0.0;
    for (double x : weights) {
      if (!(x >= 0.0) || !std::isfinite(x)) bad_tied("OmahaTiedTrainer: bad member weight");
      wsum += x;
    }
    if (!(wsum > 0.0)) bad_tied("OmahaTiedTrainer: zero total weight");
    for (double& x : weights) x /= wsum;

    const TiedShape sh = compute_tied_shape(t);
    const int req = opts.num_threads > 0 ? opts.num_threads : default_thread_count();
    const int threads = opts.terminals ? std::max(1, req) : std::clamp(req, 1, sh.par_width);
    ThreadPoolOptions po;
    po.num_threads = threads;
    po.qos = opts.qos;
    pool = std::make_unique<ThreadPool>(po);

    engines.resize(weights.size());
    last_used.assign(weights.size(), 0);
    resident_cap = opts.resident > 0 ? std::min(opts.resident, int(weights.size())) : int(weights.size());
    engine_opts = opts;
    engine_opts.max_rank_table_bytes = opts.max_rank_table_bytes / size_t(resident_cap);
    engine_opts.max_bucket_cache_bytes = opts.max_bucket_cache_bytes / size_t(resident_cap);

    // Prebuild all members when resident == 0 (or resident >= M).
    if (opts.resident <= 0) {
      for (int m = 0; m < int(weights.size()); ++m) acquire(m);
    }
  }

  BoardEngine& acquire(int m) {
    if (!engines[size_t(m)]) {
      // Count currently resident engines; evict LRU if at cap.
      int count = 0;
      int victim = -1;
      uint64_t oldest = UINT64_MAX;
      for (int i = 0; i < int(engines.size()); ++i) {
        if (!engines[size_t(i)]) continue;
        ++count;
        if (last_used[size_t(i)] < oldest) {
          oldest = last_used[size_t(i)];
          victim = i;
        }
      }
      if (count >= resident_cap && victim >= 0) engines[size_t(victim)].reset();
      const auto t0 = std::chrono::steady_clock::now();
      MemberSpec spec = make_member(m);
      engines[size_t(m)] = std::make_unique<BoardEngine>(*tree, std::move(spec.board), std::move(spec.hands), variant,
                                                         core.tables, bucket_fn, engine_opts, pool.get());
      stats.build_s += seconds_since(t0);
      ++stats.builds;
    }
    last_used[size_t(m)] = ++lru_clock;
    return *engines[size_t(m)];
  }

  void pick_active(uint32_t iter) {
    active.clear();
    draw.clear();
    if (opts.flops_per_iteration <= 0) {
      for (int m = 0; m < int(weights.size()); ++m)
        if (weights[size_t(m)] > 0.0) active.push_back({m, weights[size_t(m)]});
      return;
    }
    const int mm = opts.flops_per_iteration;
    std::vector<double> cum(weights.size());
    std::partial_sum(weights.begin(), weights.end(), cum.begin());
    std::vector<int> count(weights.size(), 0);
    for (int j = 0; j < mm; ++j) {
      const uint64_t r = splitmix64(splitmix64(opts.seed * 0x9E3779B97F4A7C15ull + uint64_t(iter)) + uint64_t(j));
      const double u = double(r >> 11) * 0x1.0p-53 * cum.back();
      int f = int(std::upper_bound(cum.begin(), cum.end(), u) - cum.begin());
      f = std::min(f, int(weights.size()) - 1);
      while (f > 0 && weights[size_t(f)] == 0.0) --f;
      ++count[size_t(f)];
      draw.push_back(f);
    }
    for (int f = 0; f < int(weights.size()); ++f)
      if (count[size_t(f)] > 0) active.push_back({f, double(count[size_t(f)]) / double(mm)});
  }
};

OmahaTiedTrainer::OmahaTiedTrainer(const ActionTree& tree, Variant variant, std::vector<double> weights,
                                   MemberFactory make_member, std::array<uint32_t, kNumStreets> num_buckets,
                                   OmahaBucketFn bucket_fn, OmahaTiedOptions opts)
    : impl_(std::make_unique<Impl>(tree, variant, std::move(weights), std::move(make_member), num_buckets,
                                   std::move(bucket_fn), std::move(opts))) {}

OmahaTiedTrainer::~OmahaTiedTrainer() = default;

void OmahaTiedTrainer::begin_iteration() {
  if (impl_->core.in_iteration) throw std::logic_error("OmahaTiedTrainer::begin_iteration: already in iteration");
  impl_->core.df = discount_factors(impl_->opts.dcfr, impl_->core.iteration);
  impl_->pick_active(impl_->core.iteration);
  impl_->core.in_iteration = true;
}

void OmahaTiedTrainer::train_player(int p, const Hooks& hooks) {
  if (p < 0 || p > 1) bad_tied("train_player: player must be 0 or 1");
  if (!impl_->core.in_iteration) throw std::logic_error("OmahaTiedTrainer::train_player: call begin_iteration first");
  impl_->core.refresh_sigma(0);
  impl_->core.refresh_sigma(1);
  impl_->core.zero_acc(p);

  for (const auto& [m, wt] : impl_->active) {
    if (hooks.skip && hooks.skip(m)) continue;
    BoardEngine& eng = impl_->acquire(m);
    if (hooks.before) {
      const bool go = hooks.before(m, [&](int q, std::span<const float> r) { eng.set_root_reach(q, r); });
      if (!go) continue;
    }
    const auto t0 = std::chrono::steady_clock::now();
    eng.traverse(p, impl_->core, /*accumulate=*/true, wt, impl_->stats);
    impl_->stats.traverse_s += seconds_since(t0);
    if (p == 0) ++impl_->stats.member_traversals;
    if (hooks.after) hooks.after(m, wt, eng.root_cfv_[size_t(p)]);
  }

  const auto t1 = std::chrono::steady_clock::now();
  impl_->core.apply(p, impl_->opts);
  impl_->stats.apply_s += seconds_since(t1);
}

void OmahaTiedTrainer::end_iteration() {
  if (!impl_->core.in_iteration) throw std::logic_error("OmahaTiedTrainer::end_iteration: not in iteration");
  ++impl_->core.iteration;
  impl_->core.in_iteration = false;
}

void OmahaTiedTrainer::iterate(int n) {
  const Hooks empty_hooks{};
  for (int i = 0; i < n; ++i) {
    begin_iteration();
    train_player(0, empty_hooks);
    train_player(1, empty_hooks);
    end_iteration();
  }
}

void OmahaTiedTrainer::evaluate_player(int p, const Hooks& hooks, bool use_average) {
  if (p < 0 || p > 1) bad_tied("evaluate_player: player must be 0 or 1");
  if (impl_->core.in_iteration) throw std::logic_error("OmahaTiedTrainer::evaluate_player: cannot call in iteration");
  impl_->core.refresh_sigma(0, use_average);
  impl_->core.refresh_sigma(1, use_average);
  for (int m = 0; m < int(impl_->weights.size()); ++m) {
    const double wt = impl_->weights[size_t(m)];
    if (!(wt > 0.0)) continue;
    if (hooks.skip && hooks.skip(m)) continue;
    BoardEngine& eng = impl_->acquire(m);
    if (hooks.before) {
      const bool go = hooks.before(m, [&](int q, std::span<const float> r) { eng.set_root_reach(q, r); });
      if (!go) continue;
    }
    const auto t0 = std::chrono::steady_clock::now();
    eng.traverse(p, impl_->core, /*accumulate=*/false, wt, impl_->stats);
    impl_->stats.traverse_s += seconds_since(t0);
    if (hooks.after) hooks.after(m, wt, eng.root_cfv_[size_t(p)]);
  }
}

uint32_t OmahaTiedTrainer::iterations() const { return impl_->core.iteration; }
int OmahaTiedTrainer::num_members() const { return int(impl_->weights.size()); }
double OmahaTiedTrainer::weight(int member) const { return impl_->weights.at(size_t(member)); }
const std::vector<int>& OmahaTiedTrainer::last_draw() const { return impl_->draw; }
const TiedTables& OmahaTiedTrainer::tables() const { return impl_->core.tables; }
const std::vector<double>& OmahaTiedTrainer::regrets() const { return impl_->core.R; }
const std::vector<double>& OmahaTiedTrainer::cumulative() const { return impl_->core.C; }
std::vector<double> OmahaTiedTrainer::average_strategy(uint32_t node, uint32_t bucket) const {
  return impl_->core.average_strategy(node, bucket);
}
const OmahaTiedStats& OmahaTiedTrainer::stats() const { return impl_->stats; }
size_t OmahaTiedTrainer::table_bytes() const { return impl_->core.table_bytes(); }
size_t OmahaTiedTrainer::memory_bytes() const {
  size_t b = impl_->core.table_bytes();
  for (const auto& e : impl_->engines)
    if (e) b += e->memory_bytes();
  return b;
}

}  // namespace gs
