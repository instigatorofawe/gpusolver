// TerminalPipeline (M6 GPU side): every river terminal batch of a layout evaluated through the pipeline, in
// place in the arena, against the CPU scan kernel (every item) and the naive O(n^2) reference (a sample),
// with several chunks in flight, both traversers, both encode modes, and repeated iterations on the same
// resources.
#include <algorithm>
#include <cmath>
#include <random>
#include <stdexcept>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"
#include "metal/context.h"
#include "metal/terminal_pipeline.h"
#include "test_data.hpp"
#include "test_framework.hpp"

namespace {

using namespace gs;
using metal::TerminalPipeline;
using metal::TerminalTicket;

// Reach written into the arena for one chunk, kept for the reference (showdowns overwrite it in place).
struct ChunkReach {
  int chunk = -1, trav = 0;
  unsigned kinds = 0;
  std::vector<float> reach[2];  // [kind][(slot * n_boards + b) * n_opp + j]
};

const TerminalBatch* find_batch(const TreeLayout& L, int chunk, NodeKind kind) {
  for (const TerminalBatch& b : L.terminal_batches())
    if (b.chunk == chunk && b.kind == kind) return &b;
  return nullptr;
}

// Cheap reach generator (millions of rows per test): 20% exact zeros like regret-matched reach, else (0, 1).
struct ReachRng {
  uint32_t x;
  float operator()() {
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    return (x >> 8) % 5 == 0 ? 0.f : float(x >> 8) * (1.f / 16777216.f);
  }
};

ChunkReach fill_chunk(const TreeLayout& L, Arena& arena, int chunk, int trav, unsigned kinds, ReachRng& rng) {
  ChunkReach cr{chunk, trav, kinds, {}};
  const int n_opp = L.num_hands(1 - trav);
  for (int k = 0; k < 2; ++k) {
    const TerminalBatch* b = find_batch(L, chunk, k == 0 ? NodeKind::kFold : NodeKind::kShowdown);
    if (!b) continue;
    const TerminalGroup& g = L.terminal_group(b->kind);
    for (uint32_t s = 0; s < b->n_real; ++s)
      for (uint32_t bb = 0; bb < b->n_boards; ++bb) {
        float* r = arena.at<float>(L.reach_offset(g.nodes[s], int(b->board_offset + bb)));
        for (int j = 0; j < n_opp; ++j) cr.reach[k].push_back(r[j] = rng());
      }
  }
  return cr;
}

// Max error relative to |payoff| * sum(reach), over every requested (terminal, board) item vs the CPU scan
// kernel (8 terminals of a board per pass), and over items with board % naive_sample == 0 (every 7th
// terminal) vs the naive reference. Kinds that were not requested must still hold their reach (untouched).
double check_chunk(const TreeLayout& L, Arena& arena, const RiverTerminalIndex& ix,
                   const std::vector<uint16_t>& bidx, const ChunkReach& cr, int naive_sample) {
  constexpr int W = 8;
  double worst = 0;
  const int nt = ix.n_trav(), no = ix.n_opp();
  std::vector<float> ref(static_cast<size_t>(W * nt)), naive(static_cast<size_t>(nt)),
      zero(static_cast<size_t>(no));
  for (int k = 0; k < 2; ++k) {
    const TerminalBatch* b = find_batch(L, cr.chunk, k == 0 ? NodeKind::kFold : NodeKind::kShowdown);
    if (!b) continue;
    const TerminalGroup& g = L.terminal_group(b->kind);
    const bool requested = cr.kinds & (k == 0 ? metal::kFoldTerminals : metal::kShowdownTerminals);
    const uint32_t nb = b->n_boards;
    auto reach_of = [&](uint32_t s, uint32_t bb) { return &cr.reach[k][(size_t(s) * nb + bb) * size_t(no)]; };
    for (uint32_t bb = 0; bb < nb; ++bb) {
      const int gb = int(b->board_offset + bb);
      for (uint32_t s0 = 0; s0 < b->n_real; s0 += W) {
        if (!requested) {  // untouched: the reach rows are still there
          for (uint32_t s = s0; s < std::min(s0 + W, b->n_real); ++s)
            if (!std::equal(reach_of(s, bb), reach_of(s, bb) + no,
                            arena.at<float>(L.reach_offset(g.nodes[s], gb))))
              worst = 1e9;
          continue;
        }
        const float* rp[W];
        float* op[W];
        float pay[W];
        for (uint32_t l = 0; l < W; ++l) {
          const bool real = s0 + l < b->n_real;
          rp[l] = real ? reach_of(s0 + l, bb) : zero.data();
          op[l] = &ref[size_t(l) * size_t(nt)];
          pay[l] = real ? g.payoff[cr.trav][s0 + l] : 0.f;
        }
        if (k == 0)
          fold_scan<W>(ix, bidx[gb], rp, pay, op);
        else
          showdown_scan<W>(ix, bidx[gb], rp, pay, op);
        for (uint32_t l = 0; l < W && s0 + l < b->n_real; ++l) {
          const uint32_t s = s0 + l;
          double scale = 1e-9;
          for (int j = 0; j < no; ++j) scale += rp[l][j];
          scale *= std::fabs(pay[l]) + 1e-9;
          const float* out = arena.at<float>(L.cfv_offset(g.nodes[s], gb));
          for (int i = 0; i < nt; ++i) worst = std::max(worst, std::fabs(double(out[i]) - op[l][i]) / scale);
          if (gb % naive_sample == 0 && s % 7 == 0) {
            if (k == 0)
              fold_naive(ix, bidx[gb], rp[l], pay[l], naive.data());
            else
              showdown_naive(ix, bidx[gb], rp[l], pay[l], naive.data());
            for (int i = 0; i < nt; ++i)
              worst = std::max(worst, std::fabs(double(out[i]) - naive[i]) / scale);
          }
        }
      }
    }
  }
  return worst;
}

// Runs `iterations` x both traversers x every chunk through the pipeline, keeping up to max_in_flight()
// chunks submitted at once (fill chunk c + window - 1, submit it, wait for chunk c, check it), the way the
// M6 loop pipelines chunks. Returns the worst error.
double run_pipeline(metal::Context& ctx, const TreeLayout& L, const metal::TerminalPipelineOptions& o,
                    int iterations, int naive_sample, unsigned kinds = metal::kAllTerminals) {
  Arena arena(L.arena_bytes());
  const std::array<RiverTerminalIndex, 2> ix = {
      RiverTerminalIndex(L.hands(0), L.hands(1), L.unique_river_boards()),
      RiverTerminalIndex(L.hands(1), L.hands(0), L.unique_river_boards())};
  TerminalPipeline pipe(ctx, L, arena, o, {&ix[0], &ix[1]});
  const std::vector<uint16_t> bidx = L.river_board_index();
  const int C = pipe.num_chunks(), W = pipe.max_in_flight();
  CHECK(W >= 1);
  ReachRng rng{11};
  double worst = 0;
  size_t alloc_after_first = 0;
  for (int it = 0; it < iterations; ++it) {
    for (int trav : {it % 2, 1 - it % 2}) {
      std::vector<ChunkReach> pending;
      std::vector<TerminalTicket> tickets;
      int next = 0;
      for (int c = 0; c < C; ++c) {
        while (next < C && next < c + W) {
          pipe.acquire(next, kinds);  // returns at once: the ring-mate next - W == c - 1 was waited for
          pending.push_back(fill_chunk(L, arena, next, trav, kinds, rng));
          tickets.push_back(pipe.submit(next, trav, kinds));
          ++next;
        }
        pipe.wait(tickets[size_t(c)]);
        CHECK(pipe.poll(tickets[size_t(c)]));
        const metal::SubmissionTiming tm = pipe.timing(tickets[size_t(c)]);
        CHECK(tm.gpu_end >= tm.gpu_start && tm.submit_end >= tm.submit_begin);
        worst =
            std::max(worst, check_chunk(L, arena, ix[size_t(trav)], bidx, pending[size_t(c)], naive_sample));
      }
    }
    // Resources are created once: the device's allocation does not grow with iterations.
    if (it == 0)
      alloc_after_first = ctx.device().currentAllocatedSize;
    else
      CHECK(ctx.device().currentAllocatedSize <= alloc_after_first);
  }
  pipe.wait_all();
  return worst;
}

TreeConfig turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 300;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%", "a"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
  return c;
}

// PLAN §3a small tree: flop 33% (no raise), turn and river 75% + 3x.
TreeConfig srp_small_config() {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 55;
  c.effective_stack = 975;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("33%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  c.add_allin_threshold = 1.5;
  c.force_allin_threshold = 0.15;
  c.merging_threshold = 0.1;
  return c;
}

std::array<std::vector<Hole>, 2> random_overlapping_hands(const std::vector<Card>& board) {
  std::mt19937 rng(7);
  std::vector<Hole> all;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      if (!(Hole{Card(b), Card(a)}.mask() & mask_of(board))) all.push_back({Card(b), Card(a)});
  std::shuffle(all.begin(), all.end(), rng);
  return {std::vector<Hole>(all.begin(), all.begin() + 150),
          std::vector<Hole>(all.begin() + 100, all.begin() + 360)};
}

}  // namespace

TEST(terminal_pipeline_small_layout_matches_cpu_kernels) {
  metal::Context ctx;
  const ActionTree tree(turn_config());
  const std::vector<Card> board = *parse_cards("AhKd7c2s");
  const auto hands = random_overlapping_hands(board);  // n_opp != n_trav, overlapping (same_hand matters)
  // Single chunk; chunks of 7 rivers with a 2-slot ring; 5-river chunks, ring 3, 8-lane padding.
  const LayoutOptions lopts[3] = {
      {}, {.chunk_size = 7, .scratch_ring = 2}, {.chunk_size = 5, .scratch_ring = 3, .terminal_lanes = 8}};
  for (const LayoutOptions& lo : lopts) {
    const TreeLayout L(tree, board, hands, lo);
    for (metal::EncodeMode em : {metal::EncodeMode::kDirect, metal::EncodeMode::kIndirect})
      for (metal::WaitMode wm : {metal::WaitMode::kHandler, metal::WaitMode::kEventSpin}) {
        metal::TerminalPipelineOptions o;
        o.encode = em;
        o.wait = wm;
        o.concurrent_dispatch = wm == metal::WaitMode::kEventSpin;
        CHECK(run_pipeline(ctx, L, o, 3, 3) < 1e-5);
      }
    // Other kernel shapes; one kind at a time (the other kind's rows stay untouched).
    metal::TerminalPipelineOptions o;
    o.showdown_lanes = 2;
    o.showdown_threads = 256;
    o.fold_lanes = 1;
    o.fold_threads = 128;
    o.max_in_flight = 1;
    CHECK(run_pipeline(ctx, L, o, 2, 3, metal::kShowdownTerminals) < 1e-5);
    o.encode = metal::EncodeMode::kIndirect;
    CHECK(run_pipeline(ctx, L, o, 2, 3, metal::kFoldTerminals) < 1e-5);
  }
}

TEST(terminal_pipeline_isomorphic_srp_layout_matches_cpu_kernels) {
  // QsJh2h, SRP ranges, suit isomorphism (1429 river rows over 799 unique boards), chunks of 4 turn cards
  // sharing a 3-slot scratch ring: 3 chunks in flight.
  metal::Context ctx;
  const ActionTree tree(srp_small_config());
  const std::vector<Card> board = *parse_cards("QsJh2h");
  std::array<std::vector<Hole>, 2> hands;
  std::array<std::vector<float>, 2> weights;
  const char* ranges[2] = {test::kSrpOopRange, test::kSrpIpRange};
  for (int p = 0; p < 2; ++p) {
    PrivateHands ph = private_hands(Range::parse(ranges[p]), mask_of(board));
    hands[p] = std::move(ph.hands);
    weights[p] = std::move(ph.weights);
  }
  const TreeLayout L(tree, board, hands, {.chunk_size = 4, .scratch_ring = 3, .use_isomorphism = true},
                     isomorphic_outcomes, weights);
  CHECK_EQ(L.num_boards(Street::kRiver), 1429);
  CHECK_EQ(L.num_chunks(), 9);
  CHECK(L.scratch_pooled(Street::kRiver));
  metal::TerminalPipelineOptions o;  // defaults: L4/512 showdown, L4/64 fold, 3 in flight, direct
  CHECK(run_pipeline(ctx, L, o, 1, 53) < 1e-5);
  o.encode = metal::EncodeMode::kIndirect;
  o.wait = metal::WaitMode::kHandler;
  CHECK(run_pipeline(ctx, L, o, 1, 53) < 1e-5);
}

TEST(terminal_pipeline_rejects_ring_conflicts_and_bad_options) {
  metal::Context ctx;
  const ActionTree tree(turn_config());
  const std::vector<Card> board = *parse_cards("AhKd7c2s");
  const TreeLayout L(tree, board, random_overlapping_hands(board), {.chunk_size = 4, .scratch_ring = 3});
  Arena arena(L.arena_bytes());
  {
    TerminalPipeline pipe(ctx, L, arena);
    CHECK_EQ(pipe.max_in_flight(), 3);
    CHECK_EQ(pipe.num_chunks(), 12);
    CHECK(pipe.items(0) > pipe.real_items(0) || pipe.items(0) == pipe.real_items(0));
    CHECK(pipe.table_bytes() > 0 && pipe.scratch_bytes() == L.region_bytes(ArrayKind::kScratch));
    auto throws_logic = [&](int chunk, int trav, unsigned kinds) {
      try {
        pipe.submit(chunk, trav, kinds);
      } catch (const std::logic_error&) {
        return true;
      }
      return false;
    };
    for (int rep = 0; rep < 5; ++rep) {
      // In order, 3 in flight (= scratch_ring): chunk 3 shares ring slot 0 and resource slot 0 with chunk 0.
      // Submitting it while chunk 0 runs is a caller bug, detected before submit() would wait for the slot.
      const TerminalTicket t0 = pipe.submit(0, rep % 2), t1 = pipe.submit(1, rep % 2);
      const TerminalTicket t2 = pipe.submit(2, rep % 2);
      CHECK(throws_logic(3, rep % 2, metal::kAllTerminals) || pipe.poll(t0));  // unless chunk 0 finished
      // acquire() waits for the ring-mate, after which the CPU may write chunk 3's rows and submit it.
      pipe.acquire(3);
      CHECK(pipe.poll(t0));
      const TerminalTicket t3 = pipe.submit(3, rep % 2);
      CHECK(throws_logic(3, 1 - rep % 2, metal::kShowdownTerminals) || pipe.poll(t3));  // same chunk again
      pipe.wait(t1);
      pipe.wait(t2);
      pipe.wait(t3);
      pipe.wait_all();  // (the second chunk-3 submission, if chunk 3 had finished and it went through)
    }
    // Fold and showdown rows of a chunk are disjoint: they may be in flight as separate submissions.
    const TerminalTicket tf = pipe.submit(5, 0, metal::kFoldTerminals);
    const TerminalTicket ts = pipe.submit(5, 0, metal::kShowdownTerminals);
    pipe.wait(tf);
    pipe.wait(ts);
    pipe.acquire(5, metal::kFoldTerminals);
    bool bad_chunk = false;
    try {
      pipe.submit(12, 0);
    } catch (const std::invalid_argument&) {
      bad_chunk = true;
    }
    CHECK(bad_chunk);
    bool bad_items = false;
    try {
      (void)pipe.items(12);
    } catch (const std::invalid_argument&) {
      bad_items = true;
    }
    CHECK(bad_items);
  }
  auto rejects = [&](metal::TerminalPipelineOptions o) {
    try {
      TerminalPipeline p(ctx, L, arena, o);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  metal::TerminalPipelineOptions o;
  o.max_in_flight = 4;  // > scratch_ring
  CHECK(rejects(o));
  o = {};
  o.showdown_lanes = 3;
  CHECK(rejects(o));
  o = {};
  o.fold_threads = 32;  // the fold kernel needs 64 threads for its per-card sums
  CHECK(rejects(o));
  Arena small(1 << 20);
  bool small_rejected = false;
  try {
    TerminalPipeline p(ctx, L, small);
  } catch (const std::invalid_argument&) {
    small_rejected = true;
  }
  CHECK(small_rejected);
}
