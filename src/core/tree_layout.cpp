#include "gpusolver/tree_layout.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>

namespace gs {

ChanceOutcomes all_card_outcomes(const std::vector<Card>& board, const std::array<std::vector<Hole>, 2>&,
                                 const std::array<std::vector<float>, 2>&, bool) {
  const CardMask used = mask_of(board);
  ChanceOutcomes out;
  out.dealt.reserve(kNumCards - board.size());
  for (int c = 0; c < kNumCards; ++c)
    if (!(used & card_bit(Card(c)))) out.dealt.push_back(Card(c));
  return out;
}

int scratch_rows(const TreeNode& n, int decision_rows) {
  switch (n.kind) {
    case NodeKind::kDecision:
      return decision_rows;
    case NodeKind::kChance:
      return 2;
    case NodeKind::kFold:
      return n.street == Street::kRiver ? 2 : 1;
    case NodeKind::kShowdown:
      return 1;
  }
  return 1;
}

std::array<int64_t, kNumStreets> default_board_counts(Street initial) {
  switch (initial) {
    case Street::kFlop:
      return {1, 49, 49 * 48};
    case Street::kTurn:
      return {0, 1, 48};
    case Street::kRiver:
      return {0, 0, 1};
  }
  return {};
}

namespace {

struct Sizing {
  std::array<int, 2> strategy_stride{};
  int scratch_stride = 0;
  size_t elem = 4;
  int decision_rows = 1;

  Sizing(std::array<int, 2> n, StorageType t, int drows) : elem(storage_bytes(t)), decision_rows(drows) {
    for (int p = 0; p < 2; ++p) strategy_stride[p] = padded_hands(n[p], elem);
    scratch_stride = padded_hands(std::max(n[0], n[1]), sizeof(float));
  }
  size_t bytes(ArrayKind k, const TreeNode& n) const {
    if (k == ArrayKind::kScratch)
      return size_t(scratch_rows(n, decision_rows)) * scratch_stride * sizeof(float);
    if (n.kind != NodeKind::kDecision) return 0;
    return size_t(n.num_children) * strategy_stride[n.player] * elem;
  }
  // Zero-filled lane-padding slots appended to the river fold / showdown groups.
  size_t river_padding(const ActionTree& t) const {
    const int nf = t.count(Street::kRiver, NodeKind::kFold),
              ns = t.count(Street::kRiver, NodeKind::kShowdown);
    const size_t row = size_t(scratch_stride) * sizeof(float);
    return (round_up(nf, kTerminalLanes) - nf) * 2 * row + (round_up(ns, kTerminalLanes) - ns) * row;
  }
};

}  // namespace

namespace {

// `boards[s]`: instances of street s for regrets / cumulative strategy; `scratch_boards[s]`: board slots
// of scratch (smaller than boards[s] when pooled).
MemoryEstimate estimate_impl(const ActionTree& tree, std::array<int, 2> num_hands,
                             const std::array<int64_t, kNumStreets>& boards,
                             const std::array<int64_t, kNumStreets>& scratch_boards,
                             StorageType strategy_type, int decision_scratch_rows) {
  const Sizing sz(num_hands, strategy_type, decision_scratch_rows);
  MemoryEstimate m;
  m.scratch_stride = sz.scratch_stride;
  m.strategy_stride = sz.strategy_stride;
  std::array<size_t, kNumArrayKinds> raw{};
  for (const TreeNode& n : tree.nodes()) {
    const int s = street_index(n.street);
    const size_t b = size_t(boards[s]), sb = size_t(scratch_boards[s]);
    raw[int(ArrayKind::kRegret)] += sz.bytes(ArrayKind::kRegret, n) * b;
    raw[int(ArrayKind::kCumStrategy)] += sz.bytes(ArrayKind::kCumStrategy, n) * b;
    raw[int(ArrayKind::kScratch)] += sz.bytes(ArrayKind::kScratch, n) * sb;
    m.scratch_by_kind[int(n.kind)] += sz.bytes(ArrayKind::kScratch, n) * sb;
    m.instances[int(n.kind)] += int64_t(b);
    if (n.kind == NodeKind::kDecision)
      m.unpadded_strategy_bytes += 2 * size_t(n.num_children) * size_t(num_hands[n.player]) * sz.elem * b;
  }
  const int sr = street_index(Street::kRiver);
  const size_t row = size_t(sz.scratch_stride) * sizeof(float);
  const int nf = tree.count(Street::kRiver, NodeKind::kFold),
            ns = tree.count(Street::kRiver, NodeKind::kShowdown);
  raw[int(ArrayKind::kScratch)] += sz.river_padding(tree) * size_t(scratch_boards[sr]);
  m.scratch_by_kind[int(NodeKind::kFold)] +=
      (round_up(nf, kTerminalLanes) - nf) * 2 * row * size_t(scratch_boards[sr]);
  m.scratch_by_kind[int(NodeKind::kShowdown)] +=
      (round_up(ns, kTerminalLanes) - ns) * row * size_t(scratch_boards[sr]);
  m.river_fold_items = int64_t(round_up(nf, kTerminalLanes)) * boards[sr];
  m.river_showdown_items = int64_t(round_up(ns, kTerminalLanes)) * boards[sr];
  for (int k = 0; k < kNumArrayKinds; ++k) {
    m.bytes[k] = round_up(raw[k], kArenaPageSize);
    m.total_bytes += m.bytes[k];
  }
  return m;
}

}  // namespace

MemoryEstimate estimate_memory(const ActionTree& tree, std::array<int, 2> num_hands,
                               std::array<int64_t, kNumStreets> boards, const LayoutOptions& opts) {
  // Uniform chunking: the first chance street is split into chunks of chunk_size boards; deeper streets
  // follow with boards[s] / boards[s0 + 1] children per first-chance board.
  std::array<int64_t, kNumStreets> scratch = boards;
  const int s0 = street_index(tree.config().initial_street);
  if (s0 + 1 < kNumStreets && opts.chunk_size > 0 && opts.scratch_ring > 0 && boards[s0 + 1] > 0) {
    const int64_t b1 = boards[s0 + 1], k = std::min<int64_t>(opts.chunk_size, b1);
    const int64_t chunks = (b1 + k - 1) / k;
    if (opts.scratch_ring < chunks)
      for (int s = s0 + 1; s < kNumStreets; ++s) scratch[s] = opts.scratch_ring * k * (boards[s] / b1);
  }
  return estimate_impl(tree, num_hands, boards, scratch, opts.strategy_type, opts.decision_scratch_rows);
}

TreeLayout::TreeLayout(const ActionTree& tree, std::vector<Card> board,
                       std::array<std::vector<Hole>, 2> hands, LayoutOptions opts, ChanceProvider provider,
                       std::array<std::vector<float>, 2> weights)
    : tree_(&tree), opts_(opts), hands_(std::move(hands)) {
  auto bad = [](const std::string& m) { throw std::invalid_argument("TreeLayout: " + m); };
  const Street initial = tree.config().initial_street;
  const int s0 = street_index(initial), sr = street_index(Street::kRiver);

  // ---- Validate inputs ----
  if (int(board.size()) != 3 + s0)
    bad("board must have " + std::to_string(3 + s0) + " cards for this street");
  CardMask bm = 0;
  for (Card c : board) {
    if (c >= kNumCards || (bm & card_bit(c))) bad("invalid or duplicate board card");
    bm |= card_bit(c);
  }
  for (int p = 0; p < 2; ++p) {
    if (hands_[p].empty() || hands_[p].size() > size_t(kNumCombos)) bad("each player needs 1..1326 hands");
    for (const Hole& h : hands_[p])
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2) bad("invalid hole cards");
    if (weights[p].empty()) weights[p].assign(hands_[p].size(), 1.0f);
    if (weights[p].size() != hands_[p].size()) bad("weights must match hands");
  }
  if (opts_.chunk_size < 0) bad("chunk_size must be >= 0");
  if (opts_.decision_scratch_rows < 1) bad("decision_scratch_rows must be >= 1");
  if (opts_.scratch_ring < 0) bad("scratch_ring must be >= 0");
  if (!provider) bad("null chance provider");

  // ---- Boards ----
  BoardInstance root;
  std::copy(board.begin(), board.end(), root.cards.begin());
  root.num_cards = uint8_t(board.size());
  boards_[s0].push_back(root);
  for (int s = s0; s < sr; ++s) {
    auto& cb = child_begin_[s];
    for (size_t b = 0; b < boards_[s].size(); ++b) {
      const BoardInstance parent = boards_[s][b];
      const std::vector<Card> cards(parent.cards.begin(), parent.cards.begin() + parent.num_cards);
      ChanceOutcomes out = provider(cards, hands_, weights, opts_.use_isomorphism);
      const CardMask pm = mask_of(cards);
      CardMask seen = 0;
      for (Card c : out.dealt) {
        if (c >= kNumCards || (pm & card_bit(c)) || (seen & card_bit(c)))
          bad("provider dealt an invalid card");
        seen |= card_bit(c);
      }
      for (const IsoChild& iso : out.iso)
        if (iso.rep >= out.dealt.size()) bad("provider returned an iso child with an invalid rep");
      if (out.dealt.empty()) bad("provider dealt no cards");
      cb.push_back(uint32_t(boards_[s + 1].size()));
      for (Card c : out.dealt) {
        BoardInstance child = parent;
        child.cards[child.num_cards++] = c;
        child.parent = int32_t(b);
        boards_[s + 1].push_back(child);
      }
      outcomes_[s].push_back(std::move(out));
    }
    cb.push_back(uint32_t(boards_[s + 1].size()));
  }

  // River instance -> unique 5-card board.
  {
    std::unordered_map<CardMask, uint32_t> index;
    const auto& rb = boards_[sr];
    river_unique_.resize(rb.size());
    for (size_t b = 0; b < rb.size(); ++b) {
      std::array<Card, 5> c = rb[b].cards;
      const CardMask m = mask_of(std::vector<Card>(c.begin(), c.end()));
      auto [it, inserted] = index.try_emplace(m, uint32_t(unique_river_.size()));
      if (inserted) {
        std::sort(c.begin(), c.end());
        unique_river_.push_back(c);
      }
      river_unique_[b] = it->second;
    }
  }

  // ---- Chunks ----
  for (int s = 0; s < kNumStreets; ++s) {
    auto& cbeg = chunk_begin_[s];
    const uint32_t nb = uint32_t(boards_[s].size());
    if (s <= s0) {
      cbeg = {0, nb};
    } else if (s == s0 + 1) {
      const uint32_t step = opts_.chunk_size > 0 ? uint32_t(opts_.chunk_size) : std::max(nb, 1u);
      for (uint32_t b = 0; b < nb; b += step) cbeg.push_back(b);
      cbeg.push_back(nb);
      num_chunks_ = int(cbeg.size()) - 1;
    } else {  // follow the parent's chunk (boards are ordered parent-major)
      const auto& pc = chunk_begin_[s - 1];
      for (size_t c = 0; c + 1 < pc.size(); ++c) cbeg.push_back(child_begin_[s - 1][pc[c]]);
      cbeg.push_back(nb);
    }
    chunk_of_[s].resize(nb);
    for (size_t c = 0; c + 1 < cbeg.size(); ++c)
      for (uint32_t b = cbeg[c]; b < cbeg[c + 1]; ++b) chunk_of_[s][b] = uint32_t(c);
  }

  // ---- Sizes and prefixes ----
  const Sizing sz({num_hands(0), num_hands(1)}, opts_.strategy_type, opts_.decision_scratch_rows);
  strategy_stride_ = sz.strategy_stride;
  scratch_stride_ = sz.scratch_stride;
  const size_t n_nodes = tree.size();
  const int nf_river = tree.count(Street::kRiver, NodeKind::kFold);
  const int ns_river = tree.count(Street::kRiver, NodeKind::kShowdown);
  const size_t row = size_t(scratch_stride_) * sizeof(float);
  std::array<std::array<size_t, kNumStreets>, kNumArrayKinds> street_bpb{};
  for (int k = 0; k < kNumArrayKinds; ++k) {
    bpb_[k].resize(n_nodes);
    prefix_[k].resize(n_nodes);
    bool padded_folds = false;
    for (uint32_t i = 0; i < n_nodes; ++i) {
      const TreeNode& n = tree.node(i);
      const int s = street_index(n.street);
      if (s < s0) bad("internal: node before the initial street");
      size_t& run = street_bpb[k][s];
      if (k == int(ArrayKind::kScratch) && n.kind == NodeKind::kShowdown && !padded_folds) {
        run += (round_up(nf_river, kTerminalLanes) - nf_river) * 2 * row;  // fold-group lane padding
        padded_folds = true;
      }
      bpb_[k][i] = sz.bytes(ArrayKind(k), n);
      prefix_[k][i] = run;
      run += bpb_[k][i];
    }
    if (k == int(ArrayKind::kScratch)) {
      if (!padded_folds) street_bpb[k][sr] += (round_up(nf_river, kTerminalLanes) - nf_river) * 2 * row;
      street_bpb[k][sr] += (round_up(ns_river, kTerminalLanes) - ns_river) * row;
    }
  }

  // ---- Regions and chunk blocks ----
  std::array<int64_t, kNumStreets> counts{}, scratch_counts{};
  std::array<uint32_t, kNumStreets> max_chunk{};
  for (int s = 0; s < kNumStreets; ++s) {
    counts[s] = scratch_counts[s] = int64_t(boards_[s].size());
    const auto& cbeg = chunk_begin_[s];
    for (size_t c = 0; c + 1 < cbeg.size(); ++c) max_chunk[s] = std::max(max_chunk[s], cbeg[c + 1] - cbeg[c]);
    const int ring = opts_.scratch_ring;
    scratch_pooled_[s] = s > s0 && ring > 0 && ring < num_chunks(Street(s));
    if (scratch_pooled_[s]) scratch_counts[s] = int64_t(ring) * max_chunk[s];
  }
  mem_ = estimate_impl(tree, {num_hands(0), num_hands(1)}, counts, scratch_counts, opts_.strategy_type,
                       opts_.decision_scratch_rows);
  size_t off = 0;
  for (int k = 0; k < kNumArrayKinds; ++k) {
    region_offset_[k] = off;
    size_t at = off;
    for (int s = 0; s < kNumStreets; ++s) {
      const auto& cbeg = chunk_begin_[s];
      const size_t nc = cbeg.size() - 1;
      chunk_base_[k][s].resize(nc);
      if (k == int(ArrayKind::kScratch) && scratch_pooled_[s]) {
        const size_t slot = street_bpb[k][s] * max_chunk[s];
        for (size_t c = 0; c < nc; ++c) chunk_base_[k][s][c] = at + (c % size_t(opts_.scratch_ring)) * slot;
        at += slot * size_t(opts_.scratch_ring);
        continue;
      }
      for (size_t c = 0; c < nc; ++c) {
        chunk_base_[k][s][c] = at;
        at += street_bpb[k][s] * (cbeg[c + 1] - cbeg[c]);
      }
    }
    if (round_up(at - off, kArenaPageSize) != mem_.bytes[k]) bad("internal: layout and estimate disagree");
    off += mem_.bytes[k];
  }

  // ---- Levels ----
  for (uint32_t i = 0; i < n_nodes;) {
    const TreeNode& n = tree.node(i);
    uint32_t j = i + 1;
    while (j < n_nodes && tree.node(j).street == n.street &&
           node_group(tree.node(j).kind) == node_group(n.kind) && tree.node(j).depth == n.depth)
      ++j;
    levels_.push_back({n.street, node_group(n.kind), n.depth, i, j});
    i = j;
  }
  std::stable_sort(levels_.begin(), levels_.end(), [](const NodeRange& a, const NodeRange& b) {
    return std::tuple(a.depth, int(a.street), a.group) < std::tuple(b.depth, int(b.street), b.group);
  });

  // ---- River terminal batches ----
  std::array<std::vector<uint32_t>, 2> groups;  // fold, showdown node ids (contiguous)
  for (uint32_t i = 0; i < n_nodes; ++i) {
    const TreeNode& n = tree.node(i);
    if (n.street != Street::kRiver) continue;
    if (n.kind == NodeKind::kFold) groups[0].push_back(i);
    if (n.kind == NodeKind::kShowdown) groups[1].push_back(i);
  }
  for (int c = 0; c < num_chunks(Street::kRiver); ++c) {
    const uint32_t b0 = chunk_begin_[sr][c], nb = chunk_begin_[sr][c + 1] - b0;
    for (int g = 0; g < 2; ++g) {
      if (groups[g].empty() || nb == 0) continue;
      TerminalBatch tb;
      tb.kind = g == 0 ? NodeKind::kFold : NodeKind::kShowdown;
      tb.chunk = c;
      tb.n_real = uint32_t(groups[g].size());
      tb.n_terminals = uint32_t(round_up(tb.n_real, kTerminalLanes));
      tb.n_boards = nb;
      tb.board_offset = b0;
      tb.row_stride = uint32_t(bpb_[int(ArrayKind::kScratch)][groups[g][0]] / sizeof(float));
      tb.reach_offset =
          chunk_base_[int(ArrayKind::kScratch)][sr][c] + prefix_[int(ArrayKind::kScratch)][groups[g][0]] * nb;
      tb.out_offset = tb.reach_offset + (g == 0 ? row : 0);
      tb.nodes = groups[g];
      tb.nodes.resize(tb.n_terminals, kNoNode);
      for (int p = 0; p < 2; ++p) {
        tb.payoff[p].assign(tb.n_terminals, 0.0f);
        for (uint32_t t = 0; t < tb.n_real; ++t) tb.payoff[p][t] = float(tree.payoff(groups[g][t], p));
      }
      batches_.push_back(std::move(tb));
    }
  }
}

std::vector<std::array<Card, 5>> TreeLayout::river_instance_boards() const {
  std::vector<std::array<Card, 5>> out;
  out.reserve(river_unique_.size());
  for (uint32_t u : river_unique_) out.push_back(unique_river_[u]);
  return out;
}

TreeLayout::Block TreeLayout::block(ArrayKind k, uint32_t node, int chunk) const {
  const int s = street_index(tree_->node(node).street);
  const uint32_t b0 = chunk_begin_[s][chunk], nb = chunk_begin_[s][chunk + 1] - b0;
  return {chunk_base_[int(k)][s][chunk] + prefix_[int(k)][node] * nb, int(b0), int(nb), bpb_[int(k)][node]};
}

}  // namespace gs
