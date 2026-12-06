// CUDA terminal kernels (src/cuda/terminal_eval.cu) against the CPU references, ported from test_metal.mm:
// synthetic tables with a non-trivial board index, then the real TreeLayout batch contract (in place in a
// device copy of the arena's scratch region). Plus the vec_add smoke kernel, the POD layout of cuda/kernels.h,
// and determinism (two runs bitwise equal).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "cuda/kernels.h"
#include "cuda_test_util.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"
#include "test_data.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

// cuda/kernels.h mirrors gs::TravLookup field by field (the kernels read the engine's tables as uploaded).
static_assert(sizeof(GsTravLookup) == sizeof(TravLookup));
static_assert(offsetof(GsTravLookup, g_lt) == offsetof(TravLookup, g_lt));
static_assert(offsetof(GsTravLookup, g_le) == offsetof(TravLookup, g_le));
static_assert(offsetof(GsTravLookup, c1_lt) == offsetof(TravLookup, c1_lt));
static_assert(offsetof(GsTravLookup, c1_le) == offsetof(TravLookup, c1_le));
static_assert(offsetof(GsTravLookup, c2_lt) == offsetof(TravLookup, c2_lt));
static_assert(offsetof(GsTravLookup, c2_le) == offsetof(TravLookup, c2_le));
static_assert(offsetof(GsTravLookup, c1) == offsetof(TravLookup, c1));
static_assert(offsetof(GsTravLookup, c2) == offsetof(TravLookup, c2));
static_assert(offsetof(GsTravLookup, valid) == offsetof(TravLookup, valid));
static_assert(GS_CUDA_SEG_COUNT == kSegCount);

TEST(cuda_vec_add) {
  const uint32_t n = 1000003;  // deliberately not a multiple of the block size
  std::vector<float> a(n), b(n);
  for (uint32_t i = 0; i < n; ++i) {
    a[i] = float(i);
    b[i] = 0.5f * float(i);
  }
  DeviceBuffer<float> da(a), db(b), dc(n);
  CUDA_OK(cuda::launch_vec_add(da.get(), db.get(), dc.get(), n, nullptr));
  CUDA_OK(cudaDeviceSynchronize());
  const std::vector<float> c = dc.download();
  int bad = 0;
  for (uint32_t i = 0; i < n; ++i) bad += c[i] != 1.5f * float(i);
  CHECK_EQ(bad, 0);
}

TEST(cuda_launch_rejects_bad_shapes) {
  GsTerminalParams p{};
  p.n_terminals = 6;
  p.n_boards = 1;
  const GsTerminalArgs a{};
  CHECK(cuda::launch_showdown_scan(3, 64, p, a, nullptr) == cudaErrorInvalidValue);   // lanes
  CHECK(cuda::launch_showdown_scan(2, 48, p, a, nullptr) == cudaErrorInvalidValue);   // threads % 32
  CHECK(cuda::launch_fold_scan(4, 64, p, a, nullptr) == cudaErrorInvalidValue);       // 6 % 4
  CHECK(cuda::launch_fold_scan(2, 2048, p, a, nullptr) == cudaErrorInvalidValue);     // > 1024
  GsRiverParams rp{};
  GsRiverArgs ra{};
  CHECK(cuda::launch_river_train(4, false, 256, 1, rp, ra, nullptr) == cudaErrorInvalidValue);  // no counter
  CHECK(cudaGetLastError() == cudaSuccess);  // nothing was launched
}

namespace {

std::vector<Hole> random_holes(std::mt19937& rng, int n) {
  std::vector<Hole> v;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b) v.push_back({Card(b), Card(a)});
  std::shuffle(v.begin(), v.end(), rng);
  v.resize(size_t(n));
  return v;
}

// Device copies of a RiverTerminalIndex's tables and a board index.
struct DeviceTables {
  DeviceBuffer<uint16_t> order, seg, index;
  DeviceBuffer<GsTravLookup> lookups;
  DeviceBuffer<int16_t> same;
  DeviceTables(const RiverTerminalIndex& ix, const std::vector<uint16_t>& board_index)
      : order(ix.concat_order()), seg(ix.segments()), index(board_index), lookups(ix.lookups().size()),
        same(ix.same_hand()) {
    CUDA_OK(cudaMemcpy(lookups.get(), ix.lookups().data(), ix.lookups().size() * sizeof(TravLookup),
                       cudaMemcpyHostToDevice));
  }
  GsTerminalArgs args(const float* reach, float* out, const float* payoff) const {
    GsTerminalArgs a{};
    a.reach = reach;
    a.out = out;
    a.payoff = payoff;
    a.concat_order = order.get();
    a.segments = seg.get();
    a.lookups = lookups.get();
    a.same_hand = same.get();
    a.board_index = index.get();
    return a;
  }
};

// Tables over 5 boards; the batch has 7 rows mapped to tables through a board index (duplicates, out of order,
// nonzero board_offset), like isomorphic river runouts. Returns the worst error relative to pay x sum(reach).
// `out_bits` receives the raw output (determinism checks); `n_opp` sets the opponent range size (the prefix
// array in shared memory grows with it).
double check_terminal_kernel(bool fold, int lanes, int threads, std::vector<float>* out_bits = nullptr,
                             int n_opp = 310) {
  std::mt19937 rng(5 + lanes);
  std::vector<std::array<Card, 5>> boards;
  for (int b = 0; b < 5; ++b) {
    std::array<Card, 52> deck;
    for (int i = 0; i < 52; ++i) deck[size_t(i)] = Card(i);
    std::shuffle(deck.begin(), deck.end(), rng);
    boards.push_back({deck[0], deck[1], deck[2], deck[3], deck[4]});
  }
  const RiverTerminalIndex ix(random_holes(rng, 230), random_holes(rng, n_opp), boards);
  const std::vector<uint16_t> board_index = {9, 9, 3, 0, 4, 1, 3, 2, 0};  // rows start at board_offset 2
  const uint32_t board_offset = 2;
  const int B = int(board_index.size() - board_offset), nt = ix.n_trav(), no = ix.n_opp(), K = 8;

  std::uniform_real_distribution<float> u(0.f, 1.f);
  std::vector<float> reach(size_t(K) * size_t(B) * size_t(no)), pay(static_cast<size_t>(K));
  for (auto& x : reach) x = u(rng) < 0.2f ? 0.f : u(rng);
  for (auto& x : pay) x = 0.5f + u(rng);
  DeviceBuffer<float> dR(reach), dP(pay), dO(size_t(K) * size_t(B) * size_t(nt));
  const DeviceTables T(ix, board_index);
  GsTerminalParams params{};
  params.n_trav = params.trav_stride = uint32_t(nt);
  params.n_opp = params.opp_stride = uint32_t(no);
  params.concat_stride = uint32_t(ix.concat_stride());
  params.n_boards = uint32_t(B);
  params.n_terminals = uint32_t(K);
  params.board_offset = board_offset;
  const GsTerminalArgs args = T.args(dR.get(), dO.get(), dP.get());
  CUDA_OK(fold ? cuda::launch_fold_scan(lanes, threads, params, args, nullptr)
               : cuda::launch_showdown_scan(lanes, threads, params, args, nullptr));
  CUDA_OK(cudaDeviceSynchronize());
  const std::vector<float> out = dO.download();
  if (out_bits) *out_bits = out;

  std::vector<float> ref(static_cast<size_t>(nt));
  double worst = 0;
  for (int k = 0; k < K; ++k)
    for (int b = 0; b < B; ++b) {
      const int tb = board_index[board_offset + size_t(b)];
      const float* r = &reach[(size_t(k) * size_t(B) + size_t(b)) * size_t(no)];
      if (fold) fold_naive(ix, tb, r, pay[size_t(k)], ref.data());
      else showdown_naive(ix, tb, r, pay[size_t(k)], ref.data());
      double scale = 0;
      for (int j = 0; j < no; ++j) scale += r[j];
      scale *= pay[size_t(k)];
      const float* o = &out[(size_t(k) * size_t(B) + size_t(b)) * size_t(nt)];
      for (int i = 0; i < nt; ++i) worst = std::max(worst, std::fabs(double(o[i]) - ref[size_t(i)]) / scale);
    }
  return worst;
}

}  // namespace

TEST(cuda_showdown_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int threads : {64, 256, 512, 1024}) {
      const double w = check_terminal_kernel(false, lanes, threads);
      if (!(w < 1e-5)) std::printf("    showdown L%d %d threads: worst %.3e\n", lanes, threads, w);
      CHECK(w < 1e-5);
    }
}

TEST(cuda_fold_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int threads : {64, 256}) {
      const double w = check_terminal_kernel(true, lanes, threads);
      if (!(w < 1e-5)) std::printf("    fold L%d %d threads: worst %.3e\n", lanes, threads, w);
      CHECK(w < 1e-5);
    }
}

TEST(cuda_terminal_kernels_wide_opponent_ranges) {
  // Dynamic shared memory around CUDA's 48 KiB default (static + dynamic): with 4 lanes, 1015 opponent hands
  // need 48736 bytes of prefix, under 48 KiB alone but over it with showdown_scan's static arrays (the launch
  // must raise the kernel's limit); 1100 and 1326 need more than 48 KiB of dynamic memory alone.
  for (const int n_opp : {1015, 1100, 1326})
    for (const bool fold : {false, true}) {
      const double w = check_terminal_kernel(fold, 4, 256, nullptr, n_opp);
      if (!(w < 1e-5)) std::printf("    %s L4 %d opponent hands: worst %.3e\n", fold ? "fold" : "showdown", n_opp, w);
      CHECK(w < 1e-5);
    }
}

TEST(cuda_terminal_kernels_deterministic) {
  for (const bool fold : {false, true})
    for (int lanes : {1, 4}) {
      std::vector<float> a, b;
      check_terminal_kernel(fold, lanes, 256, &a);
      check_terminal_kernel(fold, lanes, 256, &b);
      CHECK(a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
    }
}

// ---------------------------------------------------------------------------
// TreeLayout batch contract (test_metal.mm's layout_batches_on_gpu tests): every TerminalBatch of a layout run
// in place inside a device copy of the arena's scratch region (showdowns reach == out, river folds reach row ->
// output row), against the CPU showdown_scan<1> / fold_scan<1> and the naive references.
// ---------------------------------------------------------------------------
namespace {

enum class Tables { kInstance, kUnique, kUniquePermuted };

double run_layout_batches_on_gpu(const TreeLayout& L, int trav, Tables tables, int sample = 1) {
  const auto& hands_t = L.hands(trav);
  const auto& hands_o = L.hands(1 - trav);
  Arena arena(L.arena_bytes());
  const size_t so = L.region_offset(ArrayKind::kScratch), sbytes = L.region_bytes(ArrayKind::kScratch);
  DeviceBuffer<std::byte> scratch(sbytes);

  std::vector<uint16_t> board_index(size_t(L.num_boards(Street::kRiver)));
  std::vector<std::array<Card, 5>> table_boards;
  if (tables == Tables::kInstance) {
    for (size_t b = 0; b < board_index.size(); ++b) board_index[b] = uint16_t(b);
    table_boards = L.river_instance_boards();
  } else {
    board_index = L.river_board_index();
    table_boards = L.unique_river_boards();
    if (tables == Tables::kUniquePermuted) {
      std::vector<uint16_t> pos(table_boards.size());
      for (size_t u = 0; u < pos.size(); ++u) pos[u] = uint16_t(u);
      std::shuffle(pos.begin(), pos.end(), std::mt19937(11 + trav));
      std::vector<std::array<Card, 5>> permuted(table_boards.size());
      for (size_t u = 0; u < pos.size(); ++u) permuted[pos[u]] = table_boards[u];
      table_boards = std::move(permuted);
      for (auto& b : board_index) b = pos[b];
    }
  }
  const RiverTerminalIndex ix(hands_t, hands_o, std::move(table_boards));
  for (size_t b = 0; b < board_index.size(); ++b) {  // the index maps each row to its own 5 cards
    CHECK(board_index[b] < ix.n_boards());
    const auto x = ix.board(board_index[b]), y = L.board(Street::kRiver, int(b)).cards;
    CHECK(mask_of(std::vector<Card>(x.begin(), x.end())) == mask_of(std::vector<Card>(y.begin(), y.end())));
  }
  const DeviceTables T(ix, board_index);
  DeviceBuffer<float> pay[2] = {DeviceBuffer<float>(L.terminal_group(NodeKind::kFold).payoff[size_t(trav)]),
                                DeviceBuffer<float>(L.terminal_group(NodeKind::kShowdown).payoff[size_t(trav)])};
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
    CUDA_OK(cudaMemcpy(scratch.get(), arena.data() + so, sbytes, cudaMemcpyHostToDevice));
    GsTerminalParams p{};
    p.n_trav = uint32_t(ix.n_trav());
    p.n_opp = uint32_t(ix.n_opp());
    p.trav_stride = p.opp_stride = tb.row_stride;
    p.concat_stride = uint32_t(ix.concat_stride());
    p.n_boards = tb.n_boards;
    p.n_terminals = tb.n_terminals;
    p.board_offset = tb.board_offset;
    const auto* reach = reinterpret_cast<const float*>(scratch.get() + (tb.reach_offset - so));
    auto* out = reinterpret_cast<float*>(scratch.get() + (tb.out_offset - so));
    const GsTerminalArgs args = T.args(reach, out, pay[fold ? 0 : 1].get());
    CUDA_OK(fold ? cuda::launch_fold_scan(4, 64, p, args, nullptr) : cuda::launch_showdown_scan(4, 512, p, args, nullptr));
    CUDA_OK(cudaDeviceSynchronize());
    CUDA_OK(cudaMemcpy(arena.data() + so, scratch.get(), sbytes, cudaMemcpyDeviceToHost));

    std::vector<float> ref(size_t(ix.n_trav()));
    size_t k = 0;
    for (uint32_t s = 0; s < tb.n_real; ++s)
      for (uint32_t b = 0; b < tb.n_boards; ++b, k += size_t(ix.n_opp())) {
        const int gb = int(tb.board_offset + b);
        const float* r = &saved[k];
        const float* o = arena.at<float>(L.cfv_offset(g.nodes[s], gb));
        double scale = 1e-9;
        for (int j = 0; j < ix.n_opp(); ++j) scale += r[j];
        scale *= std::fabs(g.payoff[size_t(trav)][s]) + 1e-9;
        const auto compare = [&] {
          for (int i = 0; i < ix.n_trav(); ++i)
            worst = std::max(worst, std::fabs(double(o[i]) - ref[size_t(i)]) / scale);
        };
        float* po = ref.data();
        const float* pp = &g.payoff[size_t(trav)][s];
        if (fold) fold_scan<1>(ix, board_index[size_t(gb)], &r, pp, &po);
        else showdown_scan<1>(ix, board_index[size_t(gb)], &r, pp, &po);
        compare();
        if (gb % sample) continue;
        if (fold) fold_naive(ix, board_index[size_t(gb)], r, *pp, po);
        else showdown_naive(ix, board_index[size_t(gb)], r, *pp, po);
        compare();
      }
  }
  CHECK(folds > 0 && showdowns > 0);
  return worst;
}

TreeConfig layout_turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 300;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%", "a"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
  return c;
}

}  // namespace

TEST(cuda_layout_batches_match_cpu) {
  const ActionTree tree(layout_turn_config());
  const std::vector<Card> board = *parse_cards("AhKd7c2s");
  std::mt19937 rng(7);
  std::vector<Hole> all;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      if (!(Hole{Card(b), Card(a)}.mask() & mask_of(board))) all.push_back({Card(b), Card(a)});
  std::shuffle(all.begin(), all.end(), rng);
  const std::array<std::vector<Hole>, 2> hands{std::vector<Hole>(all.begin(), all.begin() + 150),
                                               std::vector<Hole>(all.begin() + 100, all.begin() + 360)};
  const LayoutOptions opts[3] = {
      {}, {.chunk_size = 7, .scratch_ring = 2}, {.chunk_size = 5, .scratch_ring = 3, .terminal_lanes = 8}};
  for (int k = 0; k < 3; ++k) {
    const TreeLayout L(tree, board, hands, opts[k]);
    CHECK(run_layout_batches_on_gpu(L, k % 2, Tables::kInstance) < 1e-5);
    CHECK(run_layout_batches_on_gpu(L, (k + 1) % 2, Tables::kUniquePermuted) < 1e-5);
  }
}

TEST(cuda_isomorphic_layout_batches_use_unique_board_tables) {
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
  const char* ranges[2] = {kSrpOopRange, kSrpIpRange};
  for (int p = 0; p < 2; ++p) {
    PrivateHands ph = private_hands(Range::parse(ranges[p]), mask_of(board));
    hands[size_t(p)] = std::move(ph.hands);
    weights[size_t(p)] = std::move(ph.weights);
  }
  const TreeLayout L(tree, board, hands, LayoutOptions{.chunk_size = 5, .scratch_ring = 2, .use_isomorphism = true},
                     isomorphic_outcomes, weights);
  CHECK_EQ(L.num_boards(Street::kRiver), 1429);
  CHECK_EQ(L.unique_river_boards().size(), 799u);
  for (int trav : {0, 1}) CHECK(run_layout_batches_on_gpu(L, trav, Tables::kUniquePermuted, 11) < 1e-5);
}
