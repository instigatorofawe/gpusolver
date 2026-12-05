#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"
#include "test_data.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

TreeConfig make(Street st, int pot, int stack, std::array<const char*, 6> sizes, double add = 1.5,
                double force = 0.15, double merge = 0.1) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse(sizes[0], sizes[1]));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse(sizes[2], sizes[3]));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse(sizes[4], sizes[5]));
  c.add_allin_threshold = add;
  c.force_allin_threshold = force;
  c.merging_threshold = merge;
  return c;
}

// A small flop tree with folds, showdowns, a raise and all-in runouts on every street.
ActionTree small_flop_tree() {
  return ActionTree(make(Street::kFlop, 100, 250, {"50%", "a", "a", "", "a", ""}));
}

// The first n combos (in a fixed order) that avoid `dead`.
std::vector<Hole> some_hands(int n, CardMask dead, int skip = 0) {
  std::vector<Hole> out;
  for (int a = 0; a < kNumCards && int(out.size()) < n; ++a)
    for (int b = a + 1; b < kNumCards && int(out.size()) < n; ++b) {
      const Hole h{Card(a), Card(b)};
      if (h.mask() & dead) continue;
      if (skip > 0) {
        --skip;
        continue;
      }
      out.push_back(h);
    }
  return out;
}

std::vector<Card> cards(const char* s) { return *parse_cards(s); }

struct Interval {
  size_t begin, end;
  bool pooled;
  int slot, chunk;
};

// Every (node, board) instance of every array: inside its region, 64-byte aligned, and non-overlapping,
// except pooled scratch of different chunks sharing a ring slot.
void check_layout_invariants(const TreeLayout& L) {
  const ActionTree& t = L.tree();
  size_t total = 0;
  for (int k = 0; k < kNumArrayKinds; ++k) {
    const ArrayKind kind = ArrayKind(k);
    CHECK_EQ(L.region_offset(kind) % kArenaPageSize, size_t(0));
    CHECK_EQ(L.region_bytes(kind) % kArenaPageSize, size_t(0));
    CHECK_EQ(L.region_offset(kind), total);
    total += L.region_bytes(kind);
    std::vector<Interval> iv;
    for (uint32_t n = 0; n < t.size(); ++n) {
      const Street s = t.node(n).street;
      const size_t bytes = L.node_bytes(kind, n);
      if (kind != ArrayKind::kScratch)
        CHECK_EQ(bytes, t.node(n).kind == NodeKind::kDecision
                            ? size_t(t.node(n).num_children) * L.strategy_stride(t.node(n).player) *
                                  storage_bytes(L.options().strategy_type)
                            : size_t(0));
      else
        CHECK_EQ(bytes,
                 size_t(scratch_rows(t.node(n), L.options().decision_scratch_rows)) * L.scratch_stride() * 4);
      if (bytes == 0) continue;
      for (int b = 0; b < L.num_boards(s); ++b) {
        const size_t off = L.offset(kind, n, b);
        CHECK_EQ(off % kRowAlign, size_t(0));
        CHECK(off >= L.region_offset(kind));
        CHECK(off + bytes <= L.region_offset(kind) + L.region_bytes(kind));
        const int c = L.chunk_of(s, b);
        const bool pooled = kind == ArrayKind::kScratch && L.scratch_pooled(s);
        iv.push_back({off, off + bytes, pooled, pooled ? c % L.options().scratch_ring : -1, c});
        // block() agrees with offset().
        const auto blk = L.block(kind, n, c);
        CHECK_EQ(blk.offset + size_t(b - blk.board_begin) * blk.board_stride, off);
      }
    }
    std::sort(iv.begin(), iv.end(), [](const Interval& a, const Interval& b) { return a.begin < b.begin; });
    std::vector<Interval> active;
    int bad = 0;
    for (const Interval& x : iv) {
      std::erase_if(active, [&](const Interval& a) { return a.end <= x.begin; });
      for (const Interval& a : active) {
        const bool allowed = a.pooled && x.pooled && a.slot == x.slot && a.chunk != x.chunk;
        if (!allowed) ++bad;
      }
      active.push_back(x);
    }
    CHECK_EQ(bad, 0);
  }
  CHECK_EQ(total, L.arena_bytes());
  CHECK_EQ(L.arena_bytes() % kArenaPageSize, size_t(0));
}

void check_batches(const TreeLayout& L) {
  const ActionTree& t = L.tree();
  std::map<uint32_t, int> seen;  // node -> #batches
  const uint32_t lanes = uint32_t(L.options().terminal_lanes);
  for (const TerminalBatch& tb : L.terminal_batches()) {
    const TerminalGroup& g = L.terminal_group(tb.kind);
    CHECK(g.kind == tb.kind);
    CHECK_EQ(tb.n_terminals, g.n_terminals);
    CHECK_EQ(tb.n_real, g.n_real);
    CHECK_EQ(tb.n_terminals % lanes, 0u);
    CHECK(tb.n_real <= tb.n_terminals && tb.n_terminals - tb.n_real < lanes);
    CHECK_EQ(g.nodes.size(), size_t(tb.n_terminals));
    CHECK_EQ(g.payoff[0].size(), size_t(tb.n_terminals));
    CHECK_EQ(int(tb.board_offset), L.chunk_begin(Street::kRiver, tb.chunk));
    CHECK_EQ(int(tb.n_boards), L.chunk_begin(Street::kRiver, tb.chunk + 1) - int(tb.board_offset));
    CHECK_EQ(tb.reach_offset % kRowAlign, size_t(0));
    CHECK_EQ(size_t(tb.row_stride) * 4 % kRowAlign, size_t(0));
    if (tb.kind == NodeKind::kShowdown)
      CHECK_EQ(tb.out_offset, tb.reach_offset);
    else
      CHECK_EQ(tb.out_offset, tb.reach_offset + size_t(L.scratch_stride()) * 4);
    for (uint32_t s = 0; s < tb.n_terminals; ++s) {
      const uint32_t n = g.nodes[s];
      if (s >= tb.n_real) {
        CHECK_EQ(n, kNoNode);
        CHECK_EQ(g.payoff[0][s], 0.0f);
        // Padding rows stay inside the scratch region.
        const size_t last = tb.reach_offset + (size_t(s) * tb.n_boards + tb.n_boards - 1) * tb.row_stride * 4;
        CHECK(last + size_t(tb.row_stride) * 4 <=
              L.region_offset(ArrayKind::kScratch) + L.region_bytes(ArrayKind::kScratch));
        continue;
      }
      CHECK(t.node(n).kind == tb.kind && t.node(n).street == Street::kRiver);
      seen[n]++;
      CHECK_EQ(double(g.payoff[0][s]), t.payoff(n, 0));
      CHECK_EQ(double(g.payoff[1][s]), t.payoff(n, 1));
      for (uint32_t b = 0; b < tb.n_boards; ++b) {  // kernel addressing == layout addressing
        const size_t row = (size_t(s) * tb.n_boards + b) * tb.row_stride * 4;
        const int gb = int(tb.board_offset + b);
        CHECK_EQ(tb.reach_offset + row, L.offset(ArrayKind::kScratch, n, gb));
        CHECK_EQ(tb.reach_offset + row, L.reach_offset(n, gb));
        CHECK_EQ(tb.out_offset + row, L.cfv_offset(n, gb));
      }
    }
  }
  // Each river terminal appears in exactly one batch per chunk.
  for (uint32_t n = 0; n < t.size(); ++n)
    if (t.node(n).street == Street::kRiver && t.is_terminal(n))
      CHECK_EQ(seen[n], L.num_chunks(Street::kRiver));
}

void check_levels(const TreeLayout& L) {
  const ActionTree& t = L.tree();
  std::vector<int> covered(t.size(), 0);
  int prev_depth = -1;
  for (const NodeRange& r : L.levels()) {
    CHECK(r.begin < r.end);
    CHECK(r.depth >= prev_depth);
    prev_depth = r.depth;
    for (uint32_t i = r.begin; i < r.end; ++i) {
      covered[i]++;
      CHECK(t.node(i).street == r.street && node_group(t.node(i).kind) == r.group &&
            t.node(i).depth == r.depth);
    }
  }
  for (int c : covered) CHECK_EQ(c, 1);
}

}  // namespace

TEST(chance_default_provider_deals_every_other_card) {
  const auto out = all_card_outcomes(cards("QsJh2h"), {}, {}, true, 3);
  CHECK_EQ(out.dealt.size(), 49u);
  CHECK(out.iso.empty());
  for (Card c : out.dealt) CHECK(c != *parse_card("Qs") && c != *parse_card("Jh") && c != *parse_card("2h"));
  CHECK(std::is_sorted(out.dealt.begin(), out.dealt.end()));
}

TEST(layout_flop_boards_and_unique_river_boards) {
  const ActionTree t = small_flop_tree();
  const auto board = cards("QsJh2h");
  const CardMask dead = mask_of(board);
  const TreeLayout L(t, board, {some_hands(30, dead), some_hands(45, dead, 7)});
  CHECK_EQ(L.num_boards(Street::kFlop), 1);
  CHECK_EQ(L.num_boards(Street::kTurn), 49);
  CHECK_EQ(L.num_boards(Street::kRiver), 49 * 48);
  CHECK_EQ(L.unique_river_boards().size(), 1176u);
  std::vector<int> uses(1176, 0);
  const auto inst = L.river_instance_boards();
  for (int b = 0; b < L.num_boards(Street::kRiver); ++b) {
    const BoardInstance& bi = L.board(Street::kRiver, b);
    CHECK_EQ(int(bi.num_cards), 5);
    const BoardInstance& tb = L.board(Street::kTurn, bi.parent);
    CHECK(std::equal(tb.cards.begin(), tb.cards.begin() + 4, bi.cards.begin()));
    auto [c0, c1] = L.child_boards(Street::kTurn, bi.parent);
    CHECK(b >= c0 && b < c1);
    std::array<Card, 5> sorted = bi.cards;
    std::sort(sorted.begin(), sorted.end());
    const int u = L.river_unique_index(b);
    CHECK(L.unique_river_boards()[u] == sorted);
    CHECK(inst[b] == sorted);
    uses[u]++;
  }
  for (int u : uses) CHECK_EQ(u, 2);  // (t, r) and (r, t)
  CHECK_EQ(L.outcomes(Street::kFlop, 0).dealt.size(), 49u);
  CHECK_EQ(L.outcomes(Street::kTurn, 5).dealt.size(), 48u);
  CHECK_EQ(L.scratch_stride(), 48);  // 45 -> 48 floats
  CHECK_EQ(L.strategy_stride(0), 32);
  CHECK_EQ(L.strategy_stride(1), 48);
}

TEST(layout_invariants_unchunked_chunked_pooled) {
  const ActionTree t = small_flop_tree();
  const auto board = cards("Td9d4c");
  const CardMask dead = mask_of(board);
  const std::array<std::vector<Hole>, 2> hands{some_hands(37, dead), some_hands(20, dead, 3)};
  for (int variant = 0; variant < 6; ++variant) {
    LayoutOptions o;
    if (variant >= 1) o.chunk_size = 5;  // 49 turn cards -> 10 chunks (last has 4)
    if (variant == 2) o.scratch_ring = 3;
    if (variant == 3) {
      o.strategy_type = StorageType::kF16;
      o.decision_scratch_rows = 2;
      o.scratch_ring = 2;
      o.chunk_size = 7;
    }
    if (variant == 4) o.chunk_size = 1, o.scratch_ring = 1;
    if (variant == 5) o.chunk_size = 6, o.scratch_ring = 2, o.terminal_lanes = 8;
    const TreeLayout L(t, board, hands, o);
    check_layout_invariants(L);
    check_batches(L);
    check_levels(L);
    // Estimate (no boards, no allocation) == the actual plan.
    const MemoryEstimate e = estimate_memory(t, {37, 20}, default_board_counts(Street::kFlop), o);
    for (int k = 0; k < kNumArrayKinds; ++k) CHECK_EQ(e.bytes[k], L.memory().bytes[k]);
    CHECK_EQ(e.total_bytes, L.arena_bytes());
    if (variant == 0) {
      CHECK_EQ(L.num_chunks(), 1);
      CHECK_EQ(L.terminal_batches().size(), 2u);
    }
    if (variant == 1) {
      CHECK_EQ(L.num_chunks(), 10);
      CHECK_EQ(L.num_chunks(Street::kFlop), 1);
      CHECK_EQ(L.num_chunks(Street::kRiver), 10);
      CHECK_EQ(L.chunk_begin(Street::kTurn, 9), 45);
      CHECK_EQ(L.chunk_begin(Street::kRiver, 9), 45 * 48);
      CHECK_EQ(L.terminal_batches().size(), 20u);
      CHECK(!L.scratch_pooled(Street::kRiver));
    }
    if (variant == 5) {
      CHECK_EQ(L.terminal_group(NodeKind::kFold).n_terminals % 8, 0u);
      CHECK_EQ(L.terminal_group(NodeKind::kShowdown).n_terminals % 8, 0u);
    }
    if (variant == 2) {
      CHECK(L.scratch_pooled(Street::kTurn) && L.scratch_pooled(Street::kRiver) &&
            !L.scratch_pooled(Street::kFlop));
      const LayoutOptions o1{.chunk_size = 5};
      CHECK(L.region_bytes(ArrayKind::kScratch) <
            TreeLayout(t, board, hands, o1).region_bytes(ArrayKind::kScratch));
    }
  }
}

TEST(layout_turn_and_river_roots) {
  const ActionTree tt(make(Street::kTurn, 100, 300, {"", "", "50%", "3x", "75%", "a"}));
  const auto tb = cards("AhKd7c2s");
  const std::array<std::vector<Hole>, 2> h{some_hands(16, mask_of(tb)), some_hands(17, mask_of(tb), 2)};
  const TreeLayout L(tt, tb, h, {.chunk_size = 10});
  CHECK_EQ(L.num_boards(Street::kFlop), 0);
  CHECK_EQ(L.num_boards(Street::kTurn), 1);
  CHECK_EQ(L.num_boards(Street::kRiver), 48);
  CHECK_EQ(L.num_chunks(), 5);
  CHECK_EQ(L.unique_river_boards().size(), 48u);
  check_layout_invariants(L);
  check_batches(L);
  check_levels(L);
  const MemoryEstimate e =
      estimate_memory(tt, {16, 17}, default_board_counts(Street::kTurn), {.chunk_size = 10});
  CHECK_EQ(e.total_bytes, L.arena_bytes());

  const ActionTree rt(make(Street::kRiver, 100, 300, {"", "", "", "", "33%, 75%", "3x"}));
  const auto rb = cards("AhKd7c2s3s");
  const TreeLayout R(rt, rb, {some_hands(5, mask_of(rb)), some_hands(9, mask_of(rb))});
  CHECK_EQ(R.num_boards(Street::kRiver), 1);
  CHECK_EQ(R.num_chunks(), 1);
  CHECK_EQ(R.terminal_batches().size(), 2u);
  check_layout_invariants(R);
  check_batches(R);
}

TEST(layout_custom_provider_and_validation) {
  // A provider that deals only 3 cards per board and reports an isomorphic child.
  auto provider = [](const std::vector<Card>& board, const std::array<std::vector<Hole>, 2>& hands,
                     const std::array<std::vector<float>, 2>& weights, bool iso, int root) {
    CHECK(iso);
    CHECK_EQ(root, 3);
    CHECK_EQ(weights[0].size(), hands[0].size());
    ChanceOutcomes all = all_card_outcomes(board, hands, weights, iso, root);
    ChanceOutcomes out;
    out.dealt.assign(all.dealt.begin(), all.dealt.begin() + 3);
    IsoChild ic;
    ic.card = all.dealt[3];
    ic.rep = 1;
    ic.hand_swaps[0] = {{0, 1}};
    out.iso.push_back(ic);
    return out;
  };
  const ActionTree t = small_flop_tree();
  const auto board = cards("8c8d3h");
  const std::array<std::vector<Hole>, 2> h{some_hands(10, mask_of(board)),
                                           some_hands(10, mask_of(board), 10)};
  LayoutOptions o;
  o.use_isomorphism = true;
  const TreeLayout L(t, board, h, o, provider);
  CHECK_EQ(L.num_boards(Street::kTurn), 3);
  CHECK_EQ(L.num_boards(Street::kRiver), 9);
  CHECK_EQ(L.outcomes(Street::kFlop, 0).iso.size(), 1u);
  CHECK_EQ(int(L.outcomes(Street::kTurn, 2).iso[0].rep), 1);
  check_layout_invariants(L);
  check_batches(L);

  auto throws = [](auto&& fn) {
    try {
      fn();
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(throws([&] { TreeLayout(t, cards("8c8d"), h); }));                    // wrong board size
  CHECK(throws([&] { TreeLayout(t, cards("8c8c3h"), h); }));                  // duplicate card
  CHECK(throws([&] { TreeLayout(t, board, {std::vector<Hole>{}, h[1]}); }));  // no hands
  CHECK(throws([&] {
    TreeLayout(t, board, h, {}, [](const std::vector<Card>& b, const auto&, const auto&, bool, int) {
      return ChanceOutcomes{{b[0]}, {}};  // deals a board card
    });
  }));
  CHECK(throws([&] { TreeLayout(t, board, h, {}, all_card_outcomes, {std::vector<float>(3, 1.f), {}}); }));
  {  // repeated hand (same cards in either order)
    auto d = h;
    d[1].push_back(Hole{d[1][2].c2, d[1][2].c1});
    CHECK(throws([&] { TreeLayout(t, board, d); }));
  }
  {  // hand overlapping the board
    auto d = h;
    d[0].push_back(Hole{board[0], Card(51)});
    CHECK(throws([&] { TreeLayout(t, board, d); }));
  }
  CHECK(throws([&] { TreeLayout(t, board, h, {.terminal_lanes = 0}); }));
  // Iso children: a board card, a card also dealt, a repeated iso card, an out-of-range hand swap.
  auto iso_provider = [](int mode) {
    return [mode](const std::vector<Card>& b, const std::array<std::vector<Hole>, 2>& hs,
                  const std::array<std::vector<float>, 2>& w, bool iso, int root) {
      ChanceOutcomes o = all_card_outcomes(b, hs, w, iso, root);
      IsoChild ic;
      ic.card = o.dealt.back();
      o.dealt.pop_back();
      if (mode == 0) ic.card = b[0];
      if (mode == 1) ic.card = o.dealt[0];
      if (mode == 2) o.iso.push_back(ic);
      if (mode == 3) ic.hand_swaps[1] = {{0, uint16_t(hs[1].size())}};
      if (mode == 4) ic.card = Card(kNumCards);
      o.iso.push_back(ic);
      return o;
    };
  };
  for (int mode = 0; mode < 5; ++mode)
    CHECK(throws([&] { TreeLayout(t, board, h, {}, iso_provider(mode)); }));
  CHECK(!throws([&] { TreeLayout(t, board, h, {}, iso_provider(5)); }));
  // A temporary tree would dangle: rejected at compile time.
  static_assert(!std::is_constructible_v<TreeLayout, ActionTree&&, std::vector<Card>,
                                         std::array<std::vector<Hole>, 2>>);
  static_assert(std::is_constructible_v<TreeLayout, const ActionTree&, std::vector<Card>,
                                        std::array<std::vector<Hole>, 2>>);
}

TEST(layout_scratch_row_roles) {
  const ActionTree t = small_flop_tree();
  const auto board = cards("Td9d4c");
  const TreeLayout L(t, board, {some_hands(20, mask_of(board)), some_hands(40, mask_of(board), 3)});
  const size_t row = size_t(L.scratch_stride()) * 4;
  int seen[4][2] = {};
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& nd = t.node(n);
    const bool two =
        nd.kind == NodeKind::kChance || (nd.kind == NodeKind::kFold && nd.street == Street::kRiver);
    CHECK_EQ(reach_row(nd), 0);
    CHECK_EQ(cfv_row(nd), two ? 1 : 0);
    CHECK(cfv_row(nd) < scratch_rows(nd));
    const int b = L.num_boards(nd.street) - 1;
    CHECK_EQ(L.reach_offset(n, b), L.offset(ArrayKind::kScratch, n, b));
    CHECK_EQ(L.cfv_offset(n, b), L.offset(ArrayKind::kScratch, n, b) + (two ? row : 0));
    seen[int(nd.kind)][nd.street == Street::kRiver]++;
  }
  // The tree exercises every case: chance, river and non-river folds, showdowns, decisions.
  CHECK(seen[int(NodeKind::kChance)][0] > 0 && seen[int(NodeKind::kFold)][0] > 0 &&
        seen[int(NodeKind::kFold)][1] > 0 && seen[int(NodeKind::kShowdown)][1] > 0);
}

TEST(memory_estimate_bounds_isomorphic_layout) {
  // QsJh2h-style isomorphism: clubs and diamonds interchangeable until one of them falls, so the number of
  // rivers per turn card varies (35 or 48) and ring slots are sized by the largest chunk.
  auto suit_iso = [](const std::vector<Card>& b, const std::array<std::vector<Hole>, 2>&,
                     const std::array<std::vector<float>, 2>&, bool, int) {
    bool sym = true;
    for (size_t i = 3; i < b.size(); ++i) sym = sym && b[i] % 4 >= 2;
    const CardMask m = mask_of(b);
    ChanceOutcomes o;
    for (int x = 0; x < kNumCards; ++x)
      if (!(m & card_bit(Card(x))) && !(sym && x % 4 == 1)) o.dealt.push_back(Card(x));
    return o;
  };
  const ActionTree t = small_flop_tree();
  const auto board = cards("QsJh2h");
  const std::array<std::vector<Hole>, 2> h{some_hands(30, mask_of(board)), some_hands(45, mask_of(board), 2)};
  const LayoutOptions o{.chunk_size = 4, .scratch_ring = 3};
  const TreeLayout L(t, board, h, o, suit_iso);
  CHECK_EQ(L.num_boards(Street::kTurn), 36);
  CHECK_EQ(L.num_boards(Street::kRiver), 23 * 35 + 13 * 48);
  check_layout_invariants(L);
  check_batches(L);
  const std::array<int64_t, kNumStreets> counts{1, 36, 23 * 35 + 13 * 48};
  const MemoryEstimate bound = estimate_memory(t, {30, 45}, counts, o);  // 48 rivers per turn: upper bound
  for (int k = 0; k < kNumArrayKinds; ++k) CHECK(bound.bytes[k] >= L.memory().bytes[k]);
  CHECK_EQ(bound.bytes[0], L.memory().bytes[0]);  // only scratch depends on chunking
  int max_chunk = 0;
  for (int c = 0; c < L.num_chunks(); ++c)
    max_chunk = std::max(max_chunk, L.chunk_begin(Street::kRiver, c + 1) - L.chunk_begin(Street::kRiver, c));
  // Sizing ring slots by the average rivers per turn card (39) would underestimate the largest chunk.
  const int avg = int(counts[2] / counts[1]);
  CHECK(max_chunk > 4 * avg);
  CHECK(estimate_memory(t, {30, 45}, counts, o, avg).bytes[2] < L.memory().bytes[2]);
  CHECK(estimate_memory(t, {30, 45}, counts, o, 48).bytes[2] == bound.bytes[2]);
}

TEST(layout_arena_allocation_and_rows) {
  const ActionTree t(make(Street::kTurn, 100, 200, {"", "", "50%", "", "a", ""}));
  const auto board = cards("AhKd7c2s");
  const std::array<std::vector<Hole>, 2> h{some_hands(21, mask_of(board)), some_hands(33, mask_of(board), 5)};
  const TreeLayout L(t, board, h, {.chunk_size = 16});
  Arena arena(L.arena_bytes());
  CHECK_EQ(reinterpret_cast<uintptr_t>(arena.data()) % kArenaPageSize, uintptr_t(0));
  CHECK_EQ(arena.size(), L.arena_bytes());
  // Zero-filled; write a unique tag into every element of every instance, then read all back.
  for (size_t i = 0; i < arena.size(); i += 4096) CHECK_EQ(int(arena.data()[i]), 0);
  auto tag = [](int k, uint32_t n, int b) { return float(k * 1000003 + n * 4099 + b); };
  for (int k = 0; k < kNumArrayKinds; ++k)
    for (uint32_t n = 0; n < t.size(); ++n)
      for (int b = 0; b < L.num_boards(t.node(n).street); ++b) {
        const size_t bytes = L.node_bytes(ArrayKind(k), n);
        float* p = arena.at<float>(L.offset(ArrayKind(k), n, b));
        for (size_t e = 0; e < bytes / 4; ++e) p[e] = tag(k, n, b);
      }
  int wrong = 0;
  for (int k = 0; k < kNumArrayKinds; ++k)
    for (uint32_t n = 0; n < t.size(); ++n)
      for (int b = 0; b < L.num_boards(t.node(n).street); ++b) {
        const size_t bytes = L.node_bytes(ArrayKind(k), n);
        const float* p = arena.at<float>(L.offset(ArrayKind(k), n, b));
        for (size_t e = 0; e < bytes / 4; ++e) wrong += p[e] != tag(k, n, b);
      }
  CHECK_EQ(wrong, 0);
  arena.zero(0, arena.size());
  CHECK_EQ(int(arena.data()[arena.size() - 1]), 0);
  Arena moved = std::move(arena);
  CHECK(arena.data() == nullptr && moved.size() == L.arena_bytes());
}

namespace {
int g_allocs = 0, g_frees = 0;
}

TEST(layout_arena_custom_allocator_hook) {
  ArenaAllocator a;
  a.allocate = [](size_t bytes, void* user) -> void* {
    ++g_allocs;
    *static_cast<size_t*>(user) = bytes;
    void* p = nullptr;
    if (posix_memalign(&p, kArenaPageSize, bytes) != 0) return nullptr;
    std::memset(p, 0, bytes);
    return p;
  };
  a.deallocate = [](void* p, size_t, void*) {
    ++g_frees;
    std::free(p);
  };
  size_t seen = 0;
  a.user = &seen;
  {
    Arena arena(100000, a);
    CHECK_EQ(seen, round_up(100000, kArenaPageSize));
    CHECK_EQ(arena.size(), seen);
  }
  CHECK_EQ(g_allocs, 1);
  CHECK_EQ(g_frees, 1);
  ArenaAllocator failing;
  failing.allocate = [](size_t, void*) -> void* { return nullptr; };
  bool threw = false;
  try {
    Arena x(1, failing);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(layout_batches_index_river_terminal_tables) {
  // A RiverTerminalIndex built over river_instance_boards() is indexed by board_offset + b, exactly as
  // terminal_eval.metal does; and evaluating through batch addressing writes the node's own output row.
  const ActionTree t(make(Street::kTurn, 100, 200, {"", "", "50%", "", "a", ""}));
  const auto board = cards("AhKd7c2s");
  const std::array<std::vector<Hole>, 2> h{some_hands(21, mask_of(board)), some_hands(33, mask_of(board), 5)};
  const TreeLayout L(t, board, h, {.chunk_size = 16});
  const RiverTerminalIndex ix(h[0], h[1], L.river_instance_boards());  // traverser 0
  CHECK_EQ(ix.n_boards(), L.num_boards(Street::kRiver));
  Arena arena(L.arena_bytes());
  int checked = 0;
  std::vector<float> staged(size_t(ix.n_opp()));
  for (const TerminalBatch& tb : L.terminal_batches()) {
    const TerminalGroup& g = L.terminal_group(tb.kind);
    for (uint32_t s = 0; s < tb.n_real; ++s)
      for (uint32_t b = 0; b < tb.n_boards; ++b) {
        const int gb = int(tb.board_offset + b);
        std::array<Card, 5> want = L.board(Street::kRiver, gb).cards;
        std::sort(want.begin(), want.end());
        CHECK(ix.board(gb) == want);
        float* reach = arena.at<float>(tb.reach_offset + (size_t(s) * tb.n_boards + b) * tb.row_stride * 4);
        float* out = arena.at<float>(tb.out_offset + (size_t(s) * tb.n_boards + b) * tb.row_stride * 4);
        for (int j = 0; j < ix.n_opp(); ++j) reach[j] = staged[size_t(j)] = 0.01f * float(j + 1);
        // CPU references write as they go, so they read a staged copy (out aliases reach for showdowns).
        if (tb.kind == NodeKind::kFold)
          fold_naive(ix, gb, staged.data(), g.payoff[0][s], out);
        else
          showdown_naive(ix, gb, staged.data(), g.payoff[0][s], out);
        const size_t node_off = L.offset(ArrayKind::kScratch, g.nodes[s], gb);
        const size_t out_row = node_off + (tb.kind == NodeKind::kFold ? size_t(L.scratch_stride()) * 4 : 0);
        CHECK_EQ(size_t(reinterpret_cast<std::byte*>(out) - arena.data()), out_row);
        ++checked;
      }
  }
  CHECK(checked > 0);
}

TEST(memory_estimate_plan_trees) {
  // PLAN §3a trees, 372 / 483 hands, QsJh2h-sized boards without isomorphism.
  const ActionTree large(
      make(Street::kFlop, 55, 975, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}));
  const MemoryEstimate m = estimate_memory(large, {372, 483}, default_board_counts(Street::kFlop));
  CHECK_EQ(m.scratch_stride, 496);
  CHECK_EQ(m.strategy_stride[0], 384);
  CHECK_EQ(m.strategy_stride[1], 496);
  CHECK_EQ(m.instances[int(NodeKind::kDecision)], 20 + 186 * 49 + 970 * 2352);
  CHECK_EQ(m.bytes[0], m.bytes[1]);
  const double gib = double(size_t{1} << 30);
  CHECK_NEAR(double(m.bytes[0]) / gib, 9.609, 0.001);
  CHECK_NEAR(double(m.unpadded_strategy_bytes) / gib, 18.672, 0.001);
  // Pipelined: chunks of 4 turn cards, 3 in flight.
  const MemoryEstimate p = estimate_memory(large, {372, 483}, default_board_counts(Street::kFlop),
                                           {.chunk_size = 4, .scratch_ring = 3});
  CHECK(p.bytes[2] * 4 < m.bytes[2]);
  CHECK_EQ(p.bytes[0], m.bytes[0]);
  // 16-bit storage about halves regrets and cumulative strategy (rows pad to 32 elements: 483 -> 512).
  const MemoryEstimate h = estimate_memory(large, {372, 483}, default_board_counts(Street::kFlop),
                                           {.strategy_type = StorageType::kF16});
  CHECK_EQ(h.strategy_stride[1], 512);
  CHECK(double(h.bytes[0]) < 0.52 * double(m.bytes[0]));
  CHECK_EQ(h.bytes[2], m.bytes[2]);  // scratch stays fp32
}

TEST(layout_with_m1_isomorphism_matches_river_enumeration) {
  // M1 + M2 integration: TreeLayout driven by next_card_outcomes on QsJh2h with the SRP ranges must
  // instantiate exactly the runouts enumerate_river_boards reports, over the same unique boards.
  const auto board = cards("QsJh2h");
  std::array<std::vector<Hole>, 2> hands;
  std::array<std::vector<float>, 2> weights;
  const char* ranges[2] = {test::kSrpOopRange, test::kSrpIpRange};
  for (int p = 0; p < 2; ++p) {
    PrivateHands ph = private_hands(Range::parse(ranges[p]), mask_of(board));
    hands[p] = std::move(ph.hands);
    weights[p] = std::move(ph.weights);
  }
  const ActionTree t = small_flop_tree();
  LayoutOptions o;
  o.use_isomorphism = true;
  const TreeLayout L(t, board, hands, o, isomorphic_outcomes, weights);
  CHECK_EQ(L.num_boards(Street::kTurn), 36);
  CHECK_EQ(L.num_boards(Street::kRiver), 1429);
  CHECK_EQ(L.unique_river_boards().size(), 799u);
  check_layout_invariants(L);
  check_batches(L);

  const RiverBoardSet rb = enumerate_river_boards(board, hands, weights, true, 3);
  CHECK_EQ(rb.runouts.size(), size_t(L.num_boards(Street::kRiver)));
  CHECK_EQ(rb.boards.size(), L.unique_river_boards().size());
  std::set<CardMask> a, b;
  for (const auto& x : rb.boards) a.insert(mask_of(std::vector<Card>(x.begin(), x.end())));
  for (const auto& x : L.unique_river_boards()) b.insert(mask_of(std::vector<Card>(x.begin(), x.end())));
  CHECK(a == b);
  // Same runout order: river instance k of the layout is runout k of the enumeration.
  for (int k = 0; k < L.num_boards(Street::kRiver); ++k) {
    const auto& c = L.board(Street::kRiver, k).cards;
    CHECK_EQ(int(c[3]), int(rb.runouts[k].turn));
    CHECK_EQ(int(c[4]), int(rb.runouts[k].river));
  }
  // Without isomorphism the same provider deals every card.
  const TreeLayout F(t, board, hands, {}, isomorphic_outcomes, weights);
  CHECK_EQ(F.num_boards(Street::kRiver), 49 * 48);
}
