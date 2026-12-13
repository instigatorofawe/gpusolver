// Streaming exact best response for K-card heads-up postflop trees (PL10a).
#include "gpusolver/omaha_streaming_br.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/tree_layout.hpp"

// Match OmahaSolver's floating-point contraction semantics (no fused multiply-adds).
#pragma clang fp contract(off)

namespace gs {

namespace {

constexpr int kPad = 16;
int padded(int n) { return (n + kPad - 1) / kPad * kPad; }

[[noreturn]] void bad_br(const std::string& m) { throw std::invalid_argument("OmahaStreamingBr: " + m); }

uint64_t pack_board_key(std::span<const Card> board) {
  uint64_t key = uint64_t(board.size());
  for (Card c : board) key = (key << 6) | uint64_t(c);
  return key;
}

uint64_t next_provider_serial() {
  static std::atomic<uint64_t> n{0};
  return ++n;
}

struct BrShape {
  std::vector<int> depth_actions;
  std::vector<bool> chance_at;
  int first_chance_depth = -1;
  int par_width = 1;
  int walk_lanes = 1;
  int walk_sd_lanes = 1;
  int max_children = 1;
};

BrShape compute_shape(const ActionTree& tree) {
  BrShape sh;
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
    // River root: parallelize across root children if root is a decision node.
    const TreeNode& root = tree.node(0);
    sh.par_width = root.kind == NodeKind::kDecision ? std::max(1, int(root.num_children)) : 1;
  }
  return sh;
}

}  // namespace

struct OmahaStreamingBr::Impl {
  enum class Mode { kBestResponse, kAverage };

  struct Worker {
    std::vector<float> buf;
    std::vector<double> dbuf;
    std::vector<size_t> sigma, cfv, creach;
    std::vector<size_t> acc;
    std::vector<float> root_reach;
    TerminalScratch ts;
    std::vector<TerminalTask> tasks;
    std::unique_ptr<OmahaRiverRanks> stream_ranks;
    CardMask cached_river_mask = 0;
    uint64_t strategy_calls = 0;
    uint64_t terminal_evals = 0;

    float* sigma_row(int d) { return buf.data() + sigma[size_t(d)]; }
    float* cfv_row(int d) { return buf.data() + cfv[size_t(d)]; }
    float* creach_row(int d) { return buf.data() + creach[size_t(d)]; }
    double* acc_row(int d) { return dbuf.data() + acc[size_t(d)]; }
  };

  const ActionTree* tree_ = nullptr;
  Variant variant_ = Variant::kPlo4;
  OmahaStreamingBrOptions opts_;
  std::vector<Card> root_board_;
  std::array<HandSet, 2> hands_;
  int max_hands_ = 0;
  int row_ = 0;

  std::array<std::vector<BoardInstance>, kNumStreets> boards_;
  std::array<std::vector<uint32_t>, kNumStreets> child_begin_;
  std::vector<int32_t> river_unique_;
  std::unique_ptr<SubsetIndex> subsets_;
  std::unique_ptr<OmahaRiverRanks> ranks_;
  bool streaming_ranks_ = false;
  bool has_showdown_ = false;

  std::array<std::vector<double>, 2> payoff_;
  std::vector<double> rake_pay_;
  double num_combinations_ = 0.0;
  std::array<std::vector<double>, 2> compat_;

  BrShape shape_;
  std::unique_ptr<ThreadPool> pool_;
  std::vector<std::unique_ptr<Worker>> workers_;
  std::vector<float> slots_;        // parallel chance child outputs OR river-root action outputs
  std::vector<float> root_creach_;  // river-root opponent action child reaches when parallel

  Impl(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
       OmahaStreamingBrOptions opts)
      : tree_(&tree), variant_(variant), opts_(opts), root_board_(std::move(board)), hands_(std::move(hands)) {
    const int K = hole_cards(variant);
    const TreeConfig& cfg = tree.config();
    const int nb0 = int(root_board_.size());
    if (nb0 != 3 + street_index(cfg.initial_street)) bad_br("board size does not match tree initial street");
    CardMask root_mask = 0;
    for (Card c : root_board_) {
      if (c >= kNumCards || (root_mask & card_bit(c))) bad_br("bad board");
      root_mask |= card_bit(c);
    }
    for (int p = 0; p < 2; ++p) {
      const HandSet& h = hands_[p];
      if (h.k != K) bad_br("hands must have " + std::to_string(K) + " cards for " + std::string(variant_name(variant)));
      if (h.size() == 0) bad_br("each player needs at least one hand");
      if (h.cards.size() != h.ids.size() || h.masks.size() != h.ids.size() || h.weights.size() != h.ids.size())
        bad_br("inconsistent hand set");
      for (int i = 0; i < h.size(); ++i) {
        if (i > 0 && h.ids[size_t(i)] <= h.ids[size_t(i - 1)]) bad_br("hand ids must ascend");
        if (h.masks[size_t(i)] & root_mask) bad_br("a hand touches the board");
        if (!(h.weights[size_t(i)] > 0.f) || !std::isfinite(h.weights[size_t(i)]))
          bad_br("weights must be finite and > 0");
      }
    }
    max_hands_ = std::max(hands_[0].size(), hands_[1].size());
    row_ = padded(max_hands_);

    // Enumerate boards identically to OmahaSolver / TreeLayout default provider.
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

    shape_ = compute_shape(tree);
    const int req_threads = opts_.num_threads > 0 ? opts_.num_threads : default_thread_count();
    const int threads = std::clamp(req_threads, 1, shape_.par_width);
    ThreadPoolOptions po;
    po.num_threads = threads;
    po.qos = opts_.qos;
    pool_ = std::make_unique<ThreadPool>(po);

    subsets_ = std::make_unique<SubsetIndex>(hands_[0], hands_[1], opts_.batch_terminals);
    has_showdown_ = tree.count(NodeKind::kShowdown) > 0;
    if (has_showdown_) {
      const size_t per_board_rank_bytes = size_t(hands_[0].size()) + size_t(hands_[1].size()) + 256 * 2 + 2 + 8 + 5;
      const size_t est_rank_bytes = unique.size() * per_board_rank_bytes;
      if (est_rank_bytes <= opts_.max_rank_table_bytes) {
        ranks_ = std::make_unique<OmahaRiverRanks>(variant_info(variant).exactly_two, hands_[0], hands_[1], unique,
                                                   pool_.get());
        streaming_ranks_ = false;
      } else {
        streaming_ranks_ = true;
      }
    }

    // Compatible initial weights & N (exact OmahaSolver formula).
    for (int p = 0; p < 2; ++p) {
      const HandSet& t = hands_[p];
      const HandSet& o = hands_[1 - p];
      const int M = subsets_->per_hand();
      std::vector<double> bins(subsets_->num_bins(), 0.0);
      double total = 0.0;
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
    num_combinations_ = 0.0;
    for (int i = 0; i < hands_[0].size(); ++i)
      num_combinations_ += double(hands_[0].weights[size_t(i)]) * compat_[0][size_t(i)];
    if (!(num_combinations_ > 0.0)) bad_br("no valid hand pair");

    // Payoffs & rake_pay (exact OmahaSolver formula).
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

    // Per-worker O(depth * max_hands) workspaces.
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
        if (shape_.chance_at[d]) {
          wk->acc[d] = d64;
          d64 += row;
        }
      }
      wk->buf.assign(f, 0.f);
      wk->dbuf.assign(d64, 0.0);
      if (wi == 0) wk->root_reach.assign(row, 0.f);
      if (opts_.batch_terminals) {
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

    if (threads > 1) {
      slots_.assign(size_t(shape_.par_width) * row, 0.f);
      if (shape_.first_chance_depth < 0) root_creach_.assign(size_t(shape_.par_width) * row, 0.f);
    }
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

  std::span<const Card> board_span(Street s, int b) const {
    const BoardInstance& bi = boards_[size_t(street_index(s))][size_t(b)];
    return {bi.cards.data(), size_t(bi.num_cards)};
  }

  const OmahaRiverRanks* ensure_river_ranks(int board, Worker& w, int& out_rank_board) const {
    if (!has_showdown_) {
      out_rank_board = -1;
      return nullptr;
    }
    if (!streaming_ranks_) {
      out_rank_board = river_unique_[size_t(board)];
      return ranks_.get();
    }
    const BoardInstance& bi = boards_[size_t(street_index(Street::kRiver))][size_t(board)];
    CardMask bm = 0;
    for (int i = 0; i < 5; ++i) bm |= card_bit(bi.cards[size_t(i)]);
    if (w.cached_river_mask != bm) {
      w.stream_ranks->reset_board(0, variant_info(variant_).exactly_two, hands_[0], hands_[1], bi.cards);
      w.cached_river_mask = bm;
    }
    out_rank_board = 0;
    return w.stream_ranks.get();
  }

  void eval_terminal(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w) const {
    const TreeNode& n = tree_->node(node);
    ++w.terminal_evals;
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
    w.terminal_evals += tasks.size();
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

  template <Mode M>
  void walk(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w,
            const OmahaStrategyProvider& provider, bool top) {
    const TreeNode& n = tree_->node(node);
    switch (n.kind) {
      case NodeKind::kDecision:
        decision<M>(node, board, trav, reach, out, w, provider, top);
        return;
      case NodeKind::kChance:
        chance<M>(node, board, trav, reach, out, w, provider, top);
        return;
      case NodeKind::kFold:
      case NodeKind::kShowdown:
        if (opts_.batch_terminals) {
          const TerminalTask task{reach, out, payoff_[size_t(trav)][node], rake_pay_[node],
                                  n.kind == NodeKind::kShowdown};
          eval_terminal_batch(n.street, board, trav, {&task, 1}, w);
          return;
        }
        eval_terminal(node, board, trav, reach, out, w);
        return;
    }
  }

  template <Mode M>
  void decision(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w,
                const OmahaStrategyProvider& provider, bool top) {
    const TreeNode& n = tree_->node(node);
    const int k = n.num_children, d = n.depth;
    const int nt = hands_[size_t(trav)].size(), no = hands_[size_t(1 - trav)].size();
    const auto kids = tree_->children(node);
    const size_t row = size_t(row_);
    float* sigma = w.sigma_row(d);
    float* cfv = w.cfv_row(d);

    // Parallel river-root fan-out across root actions (bitwise identical reduction order).
    const bool river_root_par = top && shape_.first_chance_depth < 0 && d == 0 && pool_->num_threads() > 1 && k > 1;

    if (n.player == trav) {
      if (river_root_par) {
        pool_->parallel_for(0, size_t(k), 1, [&](size_t a, int wi) {
          walk<M>(kids[a], board, trav, reach, slots_.data() + a * row, *workers_[size_t(wi)], provider, false);
        });
        if constexpr (M == Mode::kBestResponse) {
          std::copy(slots_.data(), slots_.data() + nt, out);
          for (int a = 1; a < k; ++a) {
            const float* __restrict c = slots_.data() + size_t(a) * row;
            for (int i = 0; i < nt; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
          }
          return;
        } else {
          ++w.strategy_calls;
          provider(node, board_span(n.street, board), trav, sigma);
          for (int a = 0; a < k; ++a) {
            const float* __restrict sg = sigma + size_t(a) * size_t(nt);
            const float* __restrict c = slots_.data() + size_t(a) * row;
            if (a == 0) {
              for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
            } else {
              for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
            }
          }
          return;
        }
      }

      if (opts_.batch_terminals) {
        w.tasks.clear();
        for (int a = 0; a < k; ++a) {
          const uint32_t c = kids[size_t(a)];
          if (tree_->is_terminal(c))
            w.tasks.push_back({reach, cfv + size_t(a) * row, payoff_[size_t(trav)][c], rake_pay_[c],
                               tree_->node(c).kind == NodeKind::kShowdown});
        }
        if (!w.tasks.empty()) eval_terminal_batch(n.street, board, trav, w.tasks, w);
        for (int a = 0; a < k; ++a)
          if (!tree_->is_terminal(kids[size_t(a)]))
            walk<M>(kids[size_t(a)], board, trav, reach, cfv + size_t(a) * row, w, provider, top);
      } else {
        for (int a = 0; a < k; ++a) walk<M>(kids[size_t(a)], board, trav, reach, cfv + size_t(a) * row, w, provider, top);
      }

      if constexpr (M == Mode::kBestResponse) {
        std::copy(cfv, cfv + nt, out);
        for (int a = 1; a < k; ++a) {
          const float* __restrict c = cfv + size_t(a) * row;
          for (int i = 0; i < nt; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
        }
      } else {
        ++w.strategy_calls;
        provider(node, board_span(n.street, board), trav, sigma);
        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * size_t(nt);
          const float* __restrict c = cfv + size_t(a) * row;
          if (a == 0) {
            for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
          } else {
            for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
          }
        }
      }
      return;
    }

    // Opponent decision node.
    ++w.strategy_calls;
    provider(node, board_span(n.street, board), 1 - trav, sigma);

    if (river_root_par) {
      for (int a = 0; a < k; ++a) {
        const float* __restrict s = sigma + size_t(a) * size_t(no);
        float* __restrict cr = root_creach_.data() + size_t(a) * row;
        for (int j = 0; j < no; ++j) cr[j] = s[j] * reach[j];
      }
      pool_->parallel_for(0, size_t(k), 1, [&](size_t a, int wi) {
        walk<M>(kids[a], board, trav, root_creach_.data() + a * row, slots_.data() + a * row, *workers_[size_t(wi)],
                provider, false);
      });
      std::copy(slots_.data(), slots_.data() + nt, out);
      for (int a = 1; a < k; ++a) {
        const float* __restrict c = slots_.data() + size_t(a) * row;
        for (int i = 0; i < nt; ++i) out[i] += c[i];
      }
      return;
    }

    bool batch = false;
    if (opts_.batch_terminals)
      for (int a = 0; a < k; ++a) batch = batch || tree_->is_terminal(kids[size_t(a)]);
    if (batch) {
      // Multiply sigma in-place by reach (compact stride no); sigma is not read again at this node.
      for (int a = 0; a < k; ++a) {
        float* __restrict s = sigma + size_t(a) * size_t(no);
        for (int j = 0; j < no; ++j) s[j] = s[j] * reach[j];
      }
      w.tasks.clear();
      for (int a = 0; a < k; ++a) {
        const uint32_t c = kids[size_t(a)];
        if (tree_->is_terminal(c))
          w.tasks.push_back({sigma + size_t(a) * size_t(no), a == 0 ? out : cfv + size_t(a) * row,
                             payoff_[size_t(trav)][c], rake_pay_[c], tree_->node(c).kind == NodeKind::kShowdown});
      }
      eval_terminal_batch(n.street, board, trav, w.tasks, w);
      for (int a = 0; a < k; ++a) {
        const uint32_t c = kids[size_t(a)];
        if (a == 0) {
          if (!tree_->is_terminal(c)) walk<M>(c, board, trav, sigma, out, w, provider, top);
        } else {
          float* cv = cfv + size_t(a) * row;
          if (!tree_->is_terminal(c)) walk<M>(c, board, trav, sigma + size_t(a) * size_t(no), cv, w, provider, top);
          for (int i = 0; i < nt; ++i) out[i] += cv[i];
        }
      }
      return;
    }

    float* __restrict cr = w.creach_row(d);
    for (int a = 0; a < k; ++a) {
      const float* __restrict s = sigma + size_t(a) * size_t(no);
      for (int j = 0; j < no; ++j) cr[j] = s[j] * reach[j];
      if (a == 0) {
        walk<M>(kids[0], board, trav, cr, out, w, provider, top);
      } else {
        float* c = cfv;
        walk<M>(kids[size_t(a)], board, trav, cr, c, w, provider, top);
        for (int i = 0; i < nt; ++i) out[i] += c[i];
      }
    }
  }

  template <Mode M>
  void chance(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w,
              const OmahaStrategyProvider& provider, bool top) {
    const TreeNode& n = tree_->node(node);
    const Street s = n.street;
    const int d = n.depth;
    const uint32_t child = tree_->children(node)[0];
    const int nt = hands_[size_t(trav)].size(), no = hands_[size_t(1 - trav)].size();
    const int K = hands_[0].k;
    const float scale = 1.0f / float(kNumCards - (3 + street_index(s)) - 2 * K);
    float* __restrict cr = w.creach_row(d);
    for (int j = 0; j < no; ++j) cr[j] = reach[j] * scale;
    double* __restrict acc = w.acc_row(d);
    std::fill(acc, acc + nt, 0.0);
    const auto [b0, b1] = child_boards(s, board);
    const size_t row = size_t(row_);

    if (top && pool_->num_threads() > 1) {
      pool_->parallel_for(size_t(b0), size_t(b1), 1, [&](size_t cb, int wi) {
        walk<M>(child, int(cb), trav, cr, slots_.data() + (cb - size_t(b0)) * row, *workers_[size_t(wi)], provider,
                false);
      });
      for (int cb = b0; cb < b1; ++cb) {
        const float* v = slots_.data() + size_t(cb - b0) * row;
        for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
      }
    } else {
      float* v = w.cfv_row(d);
      for (int cb = b0; cb < b1; ++cb) {
        walk<M>(child, cb, trav, cr, v, w, provider, false);
        for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
      }
    }
    for (int i = 0; i < nt; ++i) out[i] = float(acc[i]);
  }

  template <Mode M>
  double run_one(int trav, const OmahaStrategyProvider& provider, std::vector<float>& out_cfv) {
    Worker& w = *workers_[0];
    const HandSet& o = hands_[size_t(1 - trav)];
    std::copy(o.weights.begin(), o.weights.end(), w.root_reach.begin());
    out_cfv.assign(size_t(hands_[size_t(trav)].size()), 0.f);
    walk<M>(0, 0, trav, w.root_reach.data(), out_cfv.data(), w, provider, true);
    double val = 0.0;
    const HandSet& t = hands_[size_t(trav)];
    for (int i = 0; i < t.size(); ++i) val += double(t.weights[size_t(i)]) * double(out_cfv[size_t(i)]);
    return val;
  }

  void reset_counters() {
    for (auto& w : workers_) {
      w->strategy_calls = 0;
      w->terminal_evals = 0;
    }
  }

  std::pair<uint64_t, uint64_t> sum_counters() const {
    uint64_t sc = 0, te = 0;
    for (const auto& w : workers_) {
      sc += w->strategy_calls;
      te += w->terminal_evals;
    }
    return {sc, te};
  }

  size_t memory_bytes() const {
    size_t b = (slots_.size() + root_creach_.size()) * sizeof(float);
    for (const auto& w : workers_) {
      b += w->buf.size() * sizeof(float) + w->dbuf.size() * sizeof(double) + w->root_reach.size() * sizeof(float);
      b += w->ts.bytes();
      if (w->stream_ranks) b += w->stream_ranks->memory_bytes();
    }
    b += subsets_->memory_bytes();
    if (ranks_) b += ranks_->memory_bytes();
    return b;
  }
};

// ---------------------------------------------------------------------------
// OmahaStreamingBr public methods
// ---------------------------------------------------------------------------

OmahaStreamingBr::OmahaStreamingBr(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands,
                                   Variant variant, OmahaStreamingBrOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), variant, opts)) {}

OmahaStreamingBr::~OmahaStreamingBr() = default;

OmahaBrResult OmahaStreamingBr::evaluate(const OmahaStrategyProvider& provider, bool compute_ev) {
  if (!provider) bad_br("strategy provider is empty");
  const auto t0 = std::chrono::steady_clock::now();
  impl_->reset_counters();
  OmahaBrResult res;
  for (int p = 0; p < 2; ++p)
    res.br_values[size_t(p)] = impl_->run_one<Impl::Mode::kBestResponse>(p, provider, res.br_root_cfv[size_t(p)]);
  const bool raked = impl_->tree_->config().raked();
  if (compute_ev || raked) {
    for (int p = 0; p < 2; ++p)
      res.ev_values[size_t(p)] = impl_->run_one<Impl::Mode::kAverage>(p, provider, res.ev_root_cfv[size_t(p)]);
  }
  if (!raked) {
    res.exploitability = 0.5 * (res.br_values[0] + res.br_values[1]);
  } else {
    res.exploitability = 0.5 * ((res.br_values[0] - res.ev_values[0]) + (res.br_values[1] - res.ev_values[1]));
  }
  res.exploitability_pct = 100.0 * res.exploitability / double(impl_->tree_->config().starting_pot);
  const auto [sc, te] = impl_->sum_counters();
  res.strategy_calls = sc;
  res.terminal_evals = te;
  res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return res;
}

std::array<double, 2> OmahaStreamingBr::best_response_values(const OmahaStrategyProvider& provider) {
  if (!provider) bad_br("strategy provider is empty");
  std::array<double, 2> br{};
  std::vector<float> cfv;
  for (int p = 0; p < 2; ++p) br[size_t(p)] = impl_->run_one<Impl::Mode::kBestResponse>(p, provider, cfv);
  return br;
}

std::array<double, 2> OmahaStreamingBr::current_values(const OmahaStrategyProvider& provider) {
  if (!provider) bad_br("strategy provider is empty");
  std::array<double, 2> ev{};
  std::vector<float> cfv;
  for (int p = 0; p < 2; ++p) ev[size_t(p)] = impl_->run_one<Impl::Mode::kAverage>(p, provider, cfv);
  return ev;
}

double OmahaStreamingBr::exploitability(const OmahaStrategyProvider& provider) {
  return evaluate(provider, false).exploitability;
}

double OmahaStreamingBr::exploitability_pct(const OmahaStrategyProvider& provider) {
  return evaluate(provider, false).exploitability_pct;
}

OmahaRootValues OmahaStreamingBr::root_values(const OmahaStrategyProvider& provider) {
  if (!provider) bad_br("strategy provider is empty");
  OmahaRootValues rv;
  const double half_pot = 0.5 * double(impl_->tree_->config().starting_pot);
  std::vector<float> cfv;
  for (int p = 0; p < 2; ++p) {
    impl_->run_one<Impl::Mode::kAverage>(p, provider, cfv);
    const int n = impl_->hands_[size_t(p)].size();
    rv.ev[size_t(p)].resize(size_t(n));
    double num = 0.0, den = 0.0;
    for (int i = 0; i < n; ++i) {
      const double w = impl_->compat_[size_t(p)][size_t(i)];
      const double ev = w > 0.0 ? double(cfv[size_t(i)]) * impl_->num_combinations_ / w + half_pot : 0.0;
      rv.ev[size_t(p)][size_t(i)] = float(ev);
      const double nw = double(impl_->hands_[size_t(p)].weights[size_t(i)]) * w;
      num += ev * nw;
      den += nw;
    }
    rv.game_value[size_t(p)] = den > 0.0 ? num / den : 0.0;
  }
  return rv;
}

const ActionTree& OmahaStreamingBr::tree() const { return *impl_->tree_; }
Variant OmahaStreamingBr::variant() const { return impl_->variant_; }
const HandSet& OmahaStreamingBr::hands(int p) const { return impl_->hands_[size_t(p)]; }
int OmahaStreamingBr::num_hands(int p) const { return impl_->hands_[size_t(p)].size(); }
double OmahaStreamingBr::num_combinations() const { return impl_->num_combinations_; }
const std::vector<Card>& OmahaStreamingBr::root_board() const { return impl_->root_board_; }
int OmahaStreamingBr::num_threads() const { return impl_->pool_->num_threads(); }
size_t OmahaStreamingBr::memory_bytes() const { return impl_->memory_bytes(); }
bool OmahaStreamingBr::streaming_ranks() const { return impl_->streaming_ranks_; }

// ---------------------------------------------------------------------------
// Built-in strategy providers
// ---------------------------------------------------------------------------

OmahaStrategyProvider make_solver_strategy_provider(const OmahaSolver& solver, bool use_current) {
  struct SolverMap {
    const OmahaSolver* solver = nullptr;
    bool use_current = false;
    std::array<std::unordered_map<uint64_t, int>, kNumStreets> board_id;
  };
  auto st = std::make_shared<SolverMap>();
  st->solver = &solver;
  st->use_current = use_current;
  for (int si = 0; si < kNumStreets; ++si) {
    const Street s = Street(si);
    const int nb = solver.num_boards(s);
    st->board_id[size_t(si)].reserve(size_t(nb) * 2 + 1);
    for (int b = 0; b < nb; ++b) {
      const BoardInstance& bi = solver.board(s, b);
      const uint64_t key = pack_board_key({bi.cards.data(), size_t(bi.num_cards)});
      st->board_id[size_t(si)].emplace(key, b);
    }
  }
  return [st](uint32_t node, std::span<const Card> board, int, float* out) {
    const Street s = st->solver->tree().node(node).street;
    const auto& map = st->board_id[size_t(street_index(s))];
    const auto it = map.find(pack_board_key(board));
    if (it == map.end()) throw std::out_of_range("make_solver_strategy_provider: unknown board");
    if (st->use_current)
      st->solver->current_strategy({node, it->second}, out);
    else
      st->solver->average_strategy({node, it->second}, out);
  };
}

OmahaStrategyProvider make_tied_strategy_provider(const ActionTree& tree, const std::array<HandSet, 2>& hands,
                                                  const TiedTables& tables, std::span<const double> table_values,
                                                  bool is_cumulative, OmahaBucketFn bucket_fn) {
  if (table_values.size() != tables.size)
    throw std::invalid_argument("make_tied_strategy_provider: table_values size mismatch");
  if (!bucket_fn) throw std::invalid_argument("make_tied_strategy_provider: empty bucket_fn");

  struct TiedProviderState {
    uint64_t serial = 0;
    std::array<HandSet, 2> hands;
    bool same_hands = false;
    std::vector<size_t> base;
    std::vector<uint8_t> actions;
    std::vector<Street> street;
    std::vector<uint32_t> buckets;
    std::vector<float> probs;
    OmahaBucketFn bucket_fn;
  };
  auto st = std::make_shared<TiedProviderState>();
  st->serial = next_provider_serial();
  st->hands = hands;
  st->same_hands = (hands[0].ids == hands[1].ids);
  st->base = tables.base;
  st->actions = tables.actions;
  st->buckets = tables.buckets;
  st->street.resize(tree.size(), Street::kFlop);
  for (uint32_t n = 0; n < tree.size(); ++n) st->street[n] = tree.node(n).street;
  st->probs.assign(tables.size, 0.f);
  st->bucket_fn = std::move(bucket_fn);

  for (uint32_t n = 0; n < tree.size(); ++n) {
    const int k = st->actions[n];
    if (k == 0) continue;
    const uint32_t nb = st->buckets[n];
    const size_t base = st->base[n];
    const float uniform = 1.0f / float(k);
    for (uint32_t b = 0; b < nb; ++b) {
      const size_t off = base + size_t(b) * size_t(k);
      if (is_cumulative) {
        double sum = 0.0;
        for (int a = 0; a < k; ++a) {
          const double v = table_values[off + size_t(a)];
          if (v > 0.0) sum += v;
        }
        if (sum > 0.0) {
          for (int a = 0; a < k; ++a) {
            const double v = table_values[off + size_t(a)];
            st->probs[off + size_t(a)] = v > 0.0 ? float(v / sum) : 0.f;
          }
        } else {
          for (int a = 0; a < k; ++a) st->probs[off + size_t(a)] = uniform;
        }
      } else {
        for (int a = 0; a < k; ++a) st->probs[off + size_t(a)] = float(table_values[off + size_t(a)]);
      }
    }
  }

  struct StreetCache {
    uint64_t board_key = 0;
    std::array<std::vector<uint32_t>, 2> ids;
    std::array<bool, 2> valid{false, false};
  };
  struct ProviderCache {
    uint64_t serial = 0;
    std::array<StreetCache, kNumStreets> street;
  };

  return [st](uint32_t node, std::span<const Card> board, int actor, float* out) {
    const int k = st->actions[node];
    const uint32_t nb = st->buckets[node];
    const size_t base = st->base[node];
    const Street s = st->street[node];
    const int si = street_index(s);
    const int nh = st->hands[size_t(actor)].size();
    const int slot_p = st->same_hands ? 0 : actor;

    // Small fixed-size thread-local LRU of provider caches (avoids unbounded TLS growth).
    constexpr int kMaxCachedProviders = 4;
    thread_local std::array<ProviderCache, kMaxCachedProviders> tls_ring{};
    thread_local int tls_next = 0;
    ProviderCache* pc = nullptr;
    for (auto& e : tls_ring) {
      if (e.serial == st->serial) {
        pc = &e;
        break;
      }
    }
    if (!pc) {
      pc = &tls_ring[size_t(tls_next)];
      tls_next = (tls_next + 1) % kMaxCachedProviders;
      pc->serial = st->serial;
      for (auto& sc : pc->street) {
        sc.board_key = 0;
        sc.valid = {false, false};
      }
    }

    StreetCache& sc = pc->street[size_t(si)];
    const uint64_t bkey = pack_board_key(board);
    if (sc.board_key != bkey) {
      sc.board_key = bkey;
      sc.valid = {false, false};
    }
    auto& ids = sc.ids[size_t(slot_p)];
    if (!sc.valid[size_t(slot_p)]) {
      ids.resize(size_t(nh));
      st->bucket_fn(s, board, st->hands[size_t(slot_p)], ids.data());
      CardMask bm = 0;
      for (Card c : board) bm |= card_bit(c);
      const auto& masks = st->hands[size_t(slot_p)].masks;
      for (int i = 0; i < nh; ++i)
        if (masks[size_t(i)] & bm) ids[size_t(i)] = kNoTiedBucket;
      sc.valid[size_t(slot_p)] = true;
    }

    const float uniform = 1.0f / float(k);
    const float* probs = st->probs.data() + base;
    for (int i = 0; i < nh; ++i) {
      const uint32_t bk = ids[size_t(i)];
      if (bk == kNoTiedBucket || bk >= nb) {
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = uniform;
      } else {
        const float* p = probs + size_t(bk) * size_t(k);
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = p[a];
      }
    }
  };
}

}  // namespace gs
