#include <vector>

#include "metal/context.h"
#include "test_framework.hpp"

TEST(metal_vec_add_on_shared_memory) {
  gs::metal::Context ctx;
  const uint32_t n = 1000003;  // deliberately not a multiple of the threadgroup size
  id<MTLBuffer> a = ctx.shared_buffer(n * sizeof(float));
  id<MTLBuffer> b = ctx.shared_buffer(n * sizeof(float));
  id<MTLBuffer> c = ctx.shared_buffer(n * sizeof(float));
  auto* pa = static_cast<float*>(a.contents);
  auto* pb = static_cast<float*>(b.contents);
  for (uint32_t i = 0; i < n; ++i) {
    pa[i] = float(i);
    pb[i] = 0.5f * float(i);
  }

  id<MTLComputePipelineState> pso = ctx.pipeline("vec_add");
  id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:a offset:0 atIndex:0];
  [enc setBuffer:b offset:0 atIndex:1];
  [enc setBuffer:c offset:0 atIndex:2];
  [enc setBytes:&n length:sizeof(n) atIndex:3];
  [enc dispatchThreads:MTLSizeMake(n, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(pso.maxTotalThreadsPerThreadgroup, 1, 1)];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);

  // Unified memory: read results directly, no blit/copy.
  const auto* pc = static_cast<const float*>(c.contents);
  int bad = 0;
  for (uint32_t i = 0; i < n; ++i) bad += pc[i] != 1.5f * float(i);
  CHECK_EQ(bad, 0);
}

// ---------------------------------------------------------------------------
// GPU terminal-evaluation kernels vs the naive CPU reference.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <string>

#include "gpusolver/terminal_eval.hpp"
#include "metal/terminal_kernels.h"

namespace {

std::vector<gs::Hole> random_holes(std::mt19937& rng, int n) {
  std::vector<gs::Hole> v;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b) v.push_back({gs::Card(b), gs::Card(a)});
  std::shuffle(v.begin(), v.end(), rng);
  v.resize(n);
  return v;
}

template <class T>
id<MTLBuffer> upload(gs::metal::Context& ctx, const std::vector<T>& v) {
  id<MTLBuffer> b = ctx.shared_buffer(std::max<size_t>(16, v.size() * sizeof(T)));
  std::memcpy(b.contents, v.data(), v.size() * sizeof(T));
  return b;
}

// Tables over 5 boards; the batch has 7 rows mapped to tables through a board index (duplicates, out of
// order, nonzero board_offset), like isomorphic river runouts.
void check_gpu_terminal_kernel(bool fold, int lanes, int tg) {
  gs::metal::Context ctx;
  std::mt19937 rng(5 + lanes);
  std::vector<std::array<gs::Card, 5>> boards;
  for (int b = 0; b < 5; ++b) {
    std::array<gs::Card, 52> deck;
    for (int i = 0; i < 52; ++i) deck[i] = gs::Card(i);
    std::shuffle(deck.begin(), deck.end(), rng);
    boards.push_back({deck[0], deck[1], deck[2], deck[3], deck[4]});
  }
  gs::RiverTerminalIndex ix(random_holes(rng, 230), random_holes(rng, 310), boards);
  const std::vector<uint16_t> board_index = {9, 9, 3, 0, 4, 1, 3, 2, 0};  // rows start at board_offset 2
  const uint32_t board_offset = 2;
  const int B = int(board_index.size() - board_offset), nt = ix.n_trav(), no = ix.n_opp(), K = 8;

  std::uniform_real_distribution<float> u(0.f, 1.f);
  std::vector<float> reach(size_t(K) * B * no), pay(K);
  for (auto& x : reach) x = u(rng) < 0.2f ? 0.f : u(rng);
  for (auto& x : pay) x = 0.5f + u(rng);
  id<MTLBuffer> bR = upload(ctx, reach), bP = upload(ctx, pay);
  id<MTLBuffer> bO = ctx.shared_buffer(size_t(K) * B * nt * sizeof(float));
  id<MTLBuffer> bOrd = upload(ctx, ix.concat_order()), bSeg = upload(ctx, ix.segments());
  id<MTLBuffer> bLk = upload(ctx, ix.lookups()), bSame = upload(ctx, ix.same_hand());
  id<MTLBuffer> bIdx = upload(ctx, board_index);
  gs::metal::TerminalParams params;
  params.n_trav = params.trav_stride = uint32_t(nt);
  params.n_opp = params.opp_stride = uint32_t(no);
  params.concat_stride = uint32_t(ix.concat_stride());
  params.n_boards = uint32_t(B);
  params.n_terminals = uint32_t(K);
  params.board_offset = board_offset;

  const std::string name = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(lanes);
  id<MTLComputePipelineState> pso = ctx.pipeline(name);
  id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:bR offset:0 atIndex:gs::metal::kTermReach];
  [enc setBuffer:bO offset:0 atIndex:gs::metal::kTermOut];
  [enc setBuffer:bP offset:0 atIndex:gs::metal::kTermPayoff];
  [enc setBuffer:bOrd offset:0 atIndex:gs::metal::kTermConcatOrder];
  [enc setBuffer:bSeg offset:0 atIndex:gs::metal::kTermSegments];
  [enc setBuffer:bLk offset:0 atIndex:gs::metal::kTermLookups];
  [enc setBytes:&params length:sizeof(params) atIndex:gs::metal::kTermParams];
  [enc setBuffer:bSame offset:0 atIndex:gs::metal::kTermSameHand];
  [enc setBuffer:bIdx offset:0 atIndex:gs::metal::kTermBoardIndex];
  if (!fold)
    [enc setThreadgroupMemoryLength:((ix.concat_stride() + 1) * lanes * sizeof(float) + 15) / 16 * 16 atIndex:0];
  [enc dispatchThreadgroups:MTLSizeMake(K / lanes, B, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);

  const float* out = static_cast<const float*>(bO.contents);
  std::vector<float> ref(nt);
  double worst = 0;
  for (int k = 0; k < K; ++k)
    for (int b = 0; b < B; ++b) {
      const int tb = board_index[board_offset + b];
      const float* r = &reach[(size_t(k) * B + b) * no];
      if (fold) gs::fold_naive(ix, tb, r, pay[k], ref.data());
      else gs::showdown_naive(ix, tb, r, pay[k], ref.data());
      double scale = 0;
      for (int j = 0; j < no; ++j) scale += r[j];
      scale *= pay[k];
      const float* o = out + (size_t(k) * B + b) * nt;
      for (int i = 0; i < nt; ++i) worst = std::max(worst, std::fabs(double(o[i]) - ref[i]) / scale);
    }
  CHECK(worst < 1e-5);
}

}  // namespace

TEST(metal_showdown_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int tg : {64, 256, 512}) check_gpu_terminal_kernel(false, lanes, tg);
}

TEST(metal_fold_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int tg : {64, 256}) check_gpu_terminal_kernel(true, lanes, tg);
}

// ---------------------------------------------------------------------------
// M2 layout -> kernel contract: TerminalBatch addressing run on the real kernels, in place inside the
// arena's scratch region (showdowns reach == out, river folds reach row -> output row), vs the naive
// references. Pins down the aliasing assumptions documented in tree_layout.hpp / docs/design/m2.md.
// ---------------------------------------------------------------------------
#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_layout.hpp"
#include "test_data.hpp"

namespace {

// How run_layout_batches_on_gpu builds the kernels' per-board tables and the row -> table board index.
enum class Tables {
  kInstance,        // one table per river row, in row order; the index is the identity
  kUnique,          // tables over unique_river_boards(), index = river_board_index()
  kUniquePermuted,  // the unique boards in a shuffled table order, index = river_board_index() composed with
                    // the shuffle: never the identity, so it exercises the indirection even without isomorphism
};

// Runs every TerminalBatch of `L` (traverser `trav`) on the GPU in place inside the arena's scratch region.
// Every (slot, board) item is compared against the CPU showdown_scan<1> / fold_scan<1> on the item's table
// board; items with board % sample == 0 are also compared against the O(n^2) naive references. The test
// first checks that the index maps every row to the 5 cards of its river instance, so the CPU references
// (which only use the board's hand ranks) can use the same index.
double run_layout_batches_on_gpu(gs::metal::Context& ctx, const gs::TreeLayout& L, int trav, Tables tables,
                                 int sample = 1) {
  using namespace gs;
  const auto& hands_t = L.hands(trav);
  const auto& hands_o = L.hands(1 - trav);
  Arena arena(L.arena_bytes());
  const size_t so = L.region_offset(ArrayKind::kScratch);
  id<MTLBuffer> scratch = ctx.wrap(arena.data() + so, L.region_bytes(ArrayKind::kScratch));
  CHECK(scratch != nil);
  if (!scratch) return 1e9;

  std::vector<uint16_t> board_index(size_t(L.num_boards(Street::kRiver)));
  std::vector<std::array<Card, 5>> table_boards;
  if (tables == Tables::kInstance) {
    for (size_t b = 0; b < board_index.size(); ++b) board_index[b] = uint16_t(b);
    table_boards = L.river_instance_boards();
  } else {
    board_index = L.river_board_index();
    table_boards = L.unique_river_boards();
    if (tables == Tables::kUniquePermuted) {
      std::vector<uint16_t> pos(table_boards.size());  // unique board u -> table position pos[u]
      for (size_t u = 0; u < pos.size(); ++u) pos[u] = uint16_t(u);
      std::shuffle(pos.begin(), pos.end(), std::mt19937(11 + trav));
      std::vector<std::array<Card, 5>> permuted(table_boards.size());
      for (size_t u = 0; u < pos.size(); ++u) permuted[pos[u]] = table_boards[u];
      table_boards = std::move(permuted);
      size_t non_identity = 0;
      for (size_t b = 0; b < board_index.size(); ++b) {
        board_index[b] = pos[board_index[b]];
        non_identity += size_t(board_index[b]) != b;
      }
      CHECK(non_identity > board_index.size() / 2);
    }
  }
  const RiverTerminalIndex ix(hands_t, hands_o, std::move(table_boards));
  for (size_t b = 0; b < board_index.size(); ++b) {  // the index maps each row to its own 5 cards
    CHECK(board_index[b] < ix.n_boards());
    const auto x = ix.board(board_index[b]), y = L.board(Street::kRiver, int(b)).cards;
    CHECK(mask_of(std::vector<Card>(x.begin(), x.end())) == mask_of(std::vector<Card>(y.begin(), y.end())));
  }
  id<MTLBuffer> bOrd = upload(ctx, ix.concat_order()), bSeg = upload(ctx, ix.segments());
  id<MTLBuffer> bLk = upload(ctx, ix.lookups()), bSame = upload(ctx, ix.same_hand());
  id<MTLBuffer> bIdx = upload(ctx, board_index);
  // Payoffs are uploaded once per kind (identical in every chunk).
  id<MTLBuffer> bPay[2] = {upload(ctx, L.terminal_group(NodeKind::kFold).payoff[trav]),
                           upload(ctx, L.terminal_group(NodeKind::kShowdown).payoff[trav])};
  std::mt19937 rng(7 + trav);
  std::uniform_real_distribution<float> u(0.f, 1.f);
  double worst = 0;
  int folds = 0, showdowns = 0;
  for (const TerminalBatch& tb : L.terminal_batches()) {
    const TerminalGroup& g = L.terminal_group(tb.kind);
    const bool fold = tb.kind == NodeKind::kFold;
    (fold ? folds : showdowns)++;
    std::vector<float> saved;  // reach as written, [slot][board][n_opp]
    for (uint32_t s = 0; s < tb.n_real; ++s)
      for (uint32_t b = 0; b < tb.n_boards; ++b) {
        float* r = arena.at<float>(L.reach_offset(g.nodes[s], int(tb.board_offset + b)));
        for (int j = 0; j < ix.n_opp(); ++j) saved.push_back(r[j] = u(rng) < 0.2f ? 0.f : u(rng));
      }
    metal::TerminalParams p;
    p.n_trav = uint32_t(ix.n_trav());
    p.n_opp = uint32_t(ix.n_opp());
    p.trav_stride = p.opp_stride = tb.row_stride;
    p.concat_stride = uint32_t(ix.concat_stride());
    p.n_boards = tb.n_boards;
    p.n_terminals = tb.n_terminals;
    p.board_offset = tb.board_offset;
    id<MTLComputePipelineState> pso = ctx.pipeline(fold ? "fold_scan_l4" : "showdown_scan_l4");
    id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:scratch offset:tb.reach_offset - so atIndex:metal::kTermReach];
    [enc setBuffer:scratch offset:tb.out_offset - so atIndex:metal::kTermOut];
    [enc setBuffer:bPay[fold ? 0 : 1] offset:0 atIndex:metal::kTermPayoff];
    [enc setBuffer:bOrd offset:0 atIndex:metal::kTermConcatOrder];
    [enc setBuffer:bSeg offset:0 atIndex:metal::kTermSegments];
    [enc setBuffer:bLk offset:0 atIndex:metal::kTermLookups];
    [enc setBytes:&p length:sizeof(p) atIndex:metal::kTermParams];
    [enc setBuffer:bSame offset:0 atIndex:metal::kTermSameHand];
    [enc setBuffer:bIdx offset:0 atIndex:metal::kTermBoardIndex];
    if (!fold)
      [enc setThreadgroupMemoryLength:((ix.concat_stride() + 1) * 4 * sizeof(float) + 15) / 16 * 16 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(tb.n_terminals / 4, tb.n_boards, 1)
        threadsPerThreadgroup:MTLSizeMake(fold ? 64 : 512, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);

    std::vector<float> ref(size_t(ix.n_trav()));
    size_t k = 0;
    for (uint32_t s = 0; s < tb.n_real; ++s)
      for (uint32_t b = 0; b < tb.n_boards; ++b, k += size_t(ix.n_opp())) {
        const int gb = int(tb.board_offset + b);
        const float* r = &saved[k];
        const float* out = arena.at<float>(L.cfv_offset(g.nodes[s], gb));
        double scale = 1e-9;
        for (int j = 0; j < ix.n_opp(); ++j) scale += r[j];
        scale *= std::fabs(g.payoff[trav][s]) + 1e-9;
        const auto compare = [&] {
          for (int i = 0; i < ix.n_trav(); ++i) worst = std::max(worst, std::fabs(double(out[i]) - ref[i]) / scale);
        };
        float* o = ref.data();  // every item: the CPU scan on the same table board
        const float* pay = &g.payoff[trav][s];
        if (fold) gs::fold_scan<1>(ix, board_index[gb], &r, pay, &o);
        else gs::showdown_scan<1>(ix, board_index[gb], &r, pay, &o);
        compare();
        if (gb % sample) continue;  // sampled items: also the naive reference
        if (fold) gs::fold_naive(ix, board_index[gb], r, *pay, o);
        else gs::showdown_naive(ix, board_index[gb], r, *pay, o);
        compare();
      }
  }
  CHECK(folds > 0 && showdowns > 0);
  return worst;
}

gs::TreeConfig turn_config() {
  using namespace gs;
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 300;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%", "a"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
  return c;
}

}  // namespace

TEST(layout_batches_on_gpu_match_naive) {
  using namespace gs;
  metal::Context ctx;
  const ActionTree tree(turn_config());
  const std::vector<Card> board = *parse_cards("AhKd7c2s");
  std::mt19937 rng(7);
  std::vector<Hole> all;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      if (!(Hole{Card(b), Card(a)}.mask() & mask_of(board))) all.push_back({Card(b), Card(a)});
  std::shuffle(all.begin(), all.end(), rng);
  // Overlapping ranges of different sizes (n_opp != n_trav), so same_hand and the stale tail matter.
  const std::array<std::vector<Hole>, 2> hands{std::vector<Hole>(all.begin(), all.begin() + 150),
                                               std::vector<Hole>(all.begin() + 100, all.begin() + 360)};
  // One chunk; chunks of 7 river boards sharing a 2-slot scratch ring; 8-lane padding (a multiple of 4).
  const LayoutOptions opts[3] = {{}, {.chunk_size = 7, .scratch_ring = 2}, {.chunk_size = 5, .scratch_ring = 3, .terminal_lanes = 8}};
  for (int k = 0; k < 3; ++k) {
    const TreeLayout L(tree, board, hands, opts[k]);
    // Without isomorphism every row is its own unique board in row order (river_board_index() is the
    // identity), so only the permuted table order makes the row -> board index non-trivial here.
    CHECK(run_layout_batches_on_gpu(ctx, L, k % 2, Tables::kInstance) < 1e-5);
    CHECK(run_layout_batches_on_gpu(ctx, L, (k + 1) % 2, Tables::kUniquePermuted) < 1e-5);
  }
}

TEST(isomorphic_layout_batches_on_gpu_use_unique_board_tables) {
  // QsJh2h with the SRP ranges and suit isomorphism: 1429 river rows over 799 unique boards. The kernels get
  // tables for the unique boards only and must reach them through river_board_index() (indexing tables by
  // row would read the wrong boards and, past row 799, out of bounds).
  using namespace gs;
  metal::Context ctx;
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 100;
  c.effective_stack = 250;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", "a"));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("a", ""));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("a", ""));
  const ActionTree tree(c);
  const std::vector<Card> board = *parse_cards("QsJh2h");
  std::array<std::vector<Hole>, 2> hands;
  std::array<std::vector<float>, 2> weights;
  const char* ranges[2] = {test::kSrpOopRange, test::kSrpIpRange};
  for (int p = 0; p < 2; ++p) {
    PrivateHands ph = private_hands(Range::parse(ranges[p]), mask_of(board));
    hands[p] = std::move(ph.hands);
    weights[p] = std::move(ph.weights);
  }
  for (const LayoutOptions& o : {LayoutOptions{.use_isomorphism = true},
                                 LayoutOptions{.chunk_size = 5, .scratch_ring = 2, .use_isomorphism = true}}) {
    const TreeLayout L(tree, board, hands, o, isomorphic_outcomes, weights);
    CHECK_EQ(L.num_boards(Street::kRiver), 1429);
    CHECK_EQ(L.unique_river_boards().size(), 799u);
    for (int trav : {0, 1})
      for (Tables t : {Tables::kUnique, Tables::kUniquePermuted})
        CHECK(run_layout_batches_on_gpu(ctx, L, trav, t, 11) < 1e-5);
  }
}
