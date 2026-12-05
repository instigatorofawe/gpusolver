// TerminalPipeline benchmark (M6 GPU side) on the PLAN §3a large tree with the SRP BTN-vs-BB ranges:
// QsJh2h with suit isomorphism (1429 river boards) and the rainbow QsJh2d without (2352), chunks of 4 turn
// cards sharing a 3-slot scratch ring.
//
// Measures, per spot:
//   1. per-chunk GPU time (one submission at a time; fold only, showdown only, both) and ns per terminal
//      item, to compare with the isolated-kernel numbers of PLAN §3b (showdown 27.6, fold 21 ns);
//   2. CPU cost of submit() (encode + commit) for direct encoding and the prebuilt indirect command buffer;
//   3. launch latency (commit -> GPU start) and completion latency (GPU end -> wait() returns) for both wait
//      modes;
//   4. end-to-end time for all chunks of one traverser with 1, 2, 3 submissions in flight;
//   5. overlap headroom: the same loop with CPU work between submissions, (a) synthetic spin (no memory
//      traffic) of a given fraction of the GPU time, (b) multithreaded writes of the chunk's terminal reach
//      rows and reads of its cfv rows (the terminal-row traffic of the real top-down / bottom-up passes).
//
// Usage: gpu_pipeline_bench [--spot iso|rainbow|both] [--reps N] [--small] [--chunk N (turn cards, default
// 4)] Numbers are indicative on a shared machine: every figure is a min (or median) over --reps repetitions.
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"
#include "metal/context.h"
#include "metal/terminal_pipeline.h"

namespace {

using namespace gs;
using metal::host_time_seconds;
using metal::TerminalPipeline;
using metal::TerminalTicket;

constexpr const char* kOopRange =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
constexpr const char* kIpRange =
    "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

TreeConfig large_config(bool small) {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 55;
  c.effective_stack = 975;
  if (small) {
    c.set_sizes(Street::kFlop, BetSizeOptions::parse("33%", ""));
    c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
    c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  } else {
    c.set_sizes(Street::kFlop, BetSizeOptions::parse("33%, 75%", "3x"));
    c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%, 100%", "3x"));
    c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
  }
  c.add_allin_threshold = 1.5;
  c.force_allin_threshold = 0.15;
  c.merging_threshold = 0.1;
  return c;
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v.empty() ? NAN : v[v.size() / 2];
}
double vmin(const std::vector<double>& v) { return v.empty() ? NAN : *std::min_element(v.begin(), v.end()); }
double vsum(const std::vector<double>& v) {
  double s = 0;
  for (double x : v) s += x;
  return s;
}

void spin_for(double seconds) {
  const double end = host_time_seconds() + seconds;
  while (host_time_seconds() < end) {
  }
}

// Terminal rows of one chunk: (reach row, cfv row, n_opp, n_trav) for every real (terminal, board) item.
struct Row {
  float* reach;
  const float* cfv;
};

class Spot {
 public:
  Spot(const char* name, const char* flop, bool iso, bool small, int chunk_size)
      : name_(name), tree_(large_config(small)), board_(*parse_cards(flop)) {
    std::array<std::vector<Hole>, 2> hands;
    std::array<std::vector<float>, 2> weights;
    const char* ranges[2] = {kOopRange, kIpRange};
    for (int p = 0; p < 2; ++p) {
      PrivateHands ph = private_hands(Range::parse(ranges[p]), mask_of(board_));
      hands[p] = std::move(ph.hands);
      weights[p] = std::move(ph.weights);
    }
    const double t0 = host_time_seconds();
    layout_ = std::make_unique<TreeLayout>(
        tree_, board_, hands,
        LayoutOptions{.chunk_size = chunk_size, .scratch_ring = 3, .use_isomorphism = iso},
        isomorphic_outcomes, weights);
    arena_ = Arena(layout_->arena_bytes());
    std::printf(
        "\n=== %s: flop %s, %s, hands %d/%d, river boards %d (unique %zu), chunks %d, layout %.0f ms\n",
        name_, flop, iso ? "isomorphism" : "no isomorphism", layout_->num_hands(0), layout_->num_hands(1),
        layout_->num_boards(Street::kRiver), layout_->unique_river_boards().size(), layout_->num_chunks(),
        (host_time_seconds() - t0) * 1e3);
    std::printf("arena %.2f GiB (lazily committed), scratch region %.2f GiB (wrapped for the GPU)\n",
                double(layout_->arena_bytes()) / (1 << 30),
                double(layout_->region_bytes(ArrayKind::kScratch)) / (1 << 30));
    // Rows per chunk (for CPU-side traffic), for traverser 0's hand counts.
    rows_.resize(size_t(layout_->num_chunks()));
    for (const TerminalBatch& b : layout_->terminal_batches()) {
      const TerminalGroup& g = layout_->terminal_group(b.kind);
      for (uint32_t s = 0; s < b.n_real; ++s)
        for (uint32_t bb = 0; bb < b.n_boards; ++bb)
          rows_[size_t(b.chunk)].push_back(
              {arena_.at<float>(layout_->reach_offset(g.nodes[s], int(b.board_offset + bb))),
               arena_.at<float>(layout_->cfv_offset(g.nodes[s], int(b.board_offset + bb)))});
    }
    for (int c = 0; c < layout_->num_chunks(); ++c) write_reach(c, 0);
  }

  const TreeLayout& layout() const { return *layout_; }
  Arena& arena() { return arena_; }
  const char* name() const { return name_; }

  // Top-down stand-in: every terminal reach row of chunk c = parent-like source row x a per-row weight
  // (the shape of reach x strategy), on all CPU cores in blocks of rows.
  void write_reach(int c, int trav) {
    const Row* rows = rows_[size_t(c)].data();
    const size_t nrows = rows_[size_t(c)].size(), nblocks = (nrows + kRowsPerBlock - 1) / kRowsPerBlock;
    const int n = layout_->num_hands(1 - trav);
    const float* src = src_.data();
    dispatch_apply(nblocks, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t blk) {
      for (size_t i = blk * kRowsPerBlock; i < std::min(nrows, (blk + 1) * kRowsPerBlock); ++i) {
        float* r = rows[i].reach;
        const float w = 0.25f + float(i % 7) * 0.1f;
        for (int j = 0; j < n; ++j) r[j] = src[j] * w;
      }
    });
  }
  // Bottom-up stand-in: reduce every terminal cfv row of chunk c (all CPU cores, blocks of rows).
  float read_cfv(int c, int trav) {
    const Row* rows = rows_[size_t(c)].data();
    const size_t nrows = rows_[size_t(c)].size(), nblocks = (nrows + kRowsPerBlock - 1) / kRowsPerBlock;
    const int n = layout_->num_hands(trav);
    sink_.assign(nblocks, 0.f);
    float* partial = sink_.data();
    dispatch_apply(nblocks, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t blk) {
      float s = 0;
      for (size_t i = blk * kRowsPerBlock; i < std::min(nrows, (blk + 1) * kRowsPerBlock); ++i)
        for (int j = 0; j < n; ++j) s += rows[i].cfv[j];
      partial[blk] = s;
    });
    float total = 0;
    for (float v : sink_) total += v;
    return total;
  }

 private:
  const char* name_;
  ActionTree tree_;
  std::vector<Card> board_;
  std::unique_ptr<TreeLayout> layout_;
  Arena arena_;
  std::vector<std::vector<Row>> rows_;
  static constexpr size_t kRowsPerBlock = 256;
  std::vector<float> sink_;
  std::vector<float> src_ = std::vector<float>(kNumCombos, 0.5f);
};

struct LoopResult {
  double wall = 0, gpu_sum = 0, cpu_busy = 0, gpu_span = 0, cpu_work = 0;
};

// All chunks of one traverser with `window` submissions in flight. cpu_td(c) runs before submit(c) (writes
// its reach), cpu_bu(c) after wait(c) (reads its cfv), in the M6 order:
//   td(0..W-2), submit; for c: { td(c+W-1), submit(c+W-1); wait(c); bu(c) }.
template <class TD, class BU>
LoopResult run_loop(TerminalPipeline& pipe, int trav, int window, TD&& td, BU&& bu,
                    unsigned kinds = metal::kAllTerminals) {
  const int C = pipe.num_chunks();
  std::vector<TerminalTicket> t(static_cast<size_t>(C));
  LoopResult r;
  double first_start = 1e300, last_end = 0;
  const double t0 = host_time_seconds();
  int next = 0;
  auto issue = [&] {
    pipe.acquire(next, kinds);  // free here: the ring-mate was waited for before its bottom-up
    const double w0 = host_time_seconds();
    td(next);
    r.cpu_work += host_time_seconds() - w0;
    const double a = host_time_seconds();
    t[size_t(next)] = pipe.submit(next, trav, kinds);
    r.cpu_busy += host_time_seconds() - a;
    ++next;
  };
  while (next < std::min(C, window - 1)) issue();
  for (int c = 0; c < C; ++c) {
    if (next < C && next < c + window) issue();
    const double a = host_time_seconds();
    pipe.wait(t[size_t(c)]);
    r.cpu_busy +=
        std::min(host_time_seconds() - a, 2e-6);  // a ready ticket costs ~nothing; waiting is free time
    const double w0 = host_time_seconds();
    bu(c);
    r.cpu_work += host_time_seconds() - w0;
    // Read the timing while the ticket's slot is still ours (it is reused `window` submissions later).
    const metal::SubmissionTiming tm = pipe.timing(t[size_t(c)]);
    r.gpu_sum += tm.gpu_seconds();
    first_start = std::min(first_start, tm.gpu_start);
    last_end = std::max(last_end, tm.gpu_end);
  }
  r.wall = host_time_seconds() - t0;
  r.gpu_span = last_end - first_start;
  return r;
}

void bench_spot(metal::Context& ctx, Spot& spot, int reps) {
  const TreeLayout& L = spot.layout();
  const int C = L.num_chunks();
  auto no_cpu = [](int) {};

  // ---- Setup ----
  double t0 = host_time_seconds();
  TerminalPipeline pipe(ctx, L, spot.arena());
  const double setup_s = host_time_seconds() - t0;
  metal::TerminalPipelineOptions io;
  io.encode = metal::EncodeMode::kIndirect;
  TerminalPipeline pipe_icb(ctx, L, spot.arena(), io);
  metal::TerminalPipelineOptions ho;
  ho.wait = metal::WaitMode::kHandler;
  TerminalPipeline pipe_handler(ctx, L, spot.arena(), ho);
  int64_t items[3] = {0, 0, 0}, real[3] = {0, 0, 0};
  const unsigned kinds[3] = {metal::kFoldTerminals, metal::kShowdownTerminals, metal::kAllTerminals};
  for (int c = 0; c < C; ++c)
    for (int k = 0; k < 3; ++k) items[k] += pipe.items(c, kinds[k]), real[k] += pipe.real_items(c, kinds[k]);
  std::printf("pipeline setup %.0f ms (tables for both directions built + uploaded: %.1f MB), %d in flight\n",
              setup_s * 1e3, double(pipe.table_bytes()) / 1e6, pipe.max_in_flight());
  std::printf("items per traverser: fold %lld (%lld real), showdown %lld (%lld real); per chunk ~%lld\n",
              (long long)items[0], (long long)real[0], (long long)items[1], (long long)real[1],
              (long long)(items[2] / C));

  // Warm up (page in the scratch region, GPU clocks).
  for (int r = 0; r < 3; ++r) run_loop(pipe, r % 2, 3, no_cpu, no_cpu);

  // ---- 1. Per-chunk GPU time, one submission at a time ----
  double idle_gpu[2][3] = {};  // [traverser][fold, showdown, both]: sum over chunks of the min GPU time
  std::printf("\n-- 1. per-chunk GPU time, 1 in flight (min over %d reps), traverser 0 / 1\n", reps);
  for (int trav = 0; trav < 2; ++trav) {
    double* gpu = idle_gpu[trav];
    std::vector<double> per_chunk(static_cast<size_t>(C), 1e9);
    for (int k = 0; k < 3; ++k) {
      std::vector<double> best(static_cast<size_t>(C), 1e9);
      for (int r = 0; r < reps; ++r)
        for (int c = 0; c < C; ++c) {
          const TerminalTicket tk = pipe.submit(c, trav, kinds[k]);
          pipe.wait(tk);
          best[size_t(c)] = std::min(best[size_t(c)], pipe.timing(tk).gpu_seconds());
        }
      gpu[k] = vsum(best);
      if (k == 2) per_chunk = best;
    }
    std::printf("  trav %d: fold %.2f ms (%.1f ns/item), showdown %.2f ms (%.1f ns/item), both %.2f ms "
                "(%.1f ns/item; sum of kinds %.2f ms)\n",
                trav, gpu[0] * 1e3, gpu[0] / double(items[0]) * 1e9, gpu[1] * 1e3,
                gpu[1] / double(items[1]) * 1e9, gpu[2] * 1e3, gpu[2] / double(items[2]) * 1e9,
                (gpu[0] + gpu[1]) * 1e3);
    std::printf("          per chunk (both kinds): min %.2f / median %.2f / max %.2f ms\n",
                vmin(per_chunk) * 1e3, median(per_chunk) * 1e3,
                *std::max_element(per_chunk.begin(), per_chunk.end()) * 1e3);
  }

  // ---- 2./3. Submit cost and latencies ----
  std::printf("\n-- 2./3. CPU submit cost and latencies (1 in flight, median over %d x %d submissions)\n",
              reps, C);
  struct Variant {
    const char* label;
    TerminalPipeline* p;
  } variants[3] = {{"direct, event-spin wait", &pipe},
                   {"indirect (ICB), event-spin", &pipe_icb},
                   {"direct, handler wait", &pipe_handler}};
  for (const Variant& v : variants) {
    std::vector<double> submit, launch, complete, wait_call;
    for (int r = 0; r < reps; ++r)
      for (int c = 0; c < C; ++c) {
        const TerminalTicket tk = v.p->submit(c, r % 2);
        v.p->wait(tk);
        const double back = host_time_seconds();
        const metal::SubmissionTiming tm = v.p->timing(tk);
        submit.push_back(tm.submit_end - tm.submit_begin);
        launch.push_back(tm.gpu_start - tm.submit_end);
        complete.push_back(back - tm.gpu_end);
      }
    std::printf(
        "  %-28s submit %.1f us (min %.1f), commit->GPU start %.1f us, GPU end->wait returns %.1f us\n",
        v.label, median(submit) * 1e6, vmin(submit) * 1e6, median(launch) * 1e6, median(complete) * 1e6);
  }

  // ---- 4. End-to-end, N in flight ----
  std::printf("\n-- 4. all %d chunks of one traverser, N in flight (min wall over %d reps)\n", C, reps);
  double best_gpu_only = 1e9;
  for (TerminalPipeline* p : {&pipe, &pipe_icb})
    for (int w = 1; w <= p->max_in_flight(); ++w) {
      LoopResult best{1e9, 0, 0, 0};
      for (int r = 0; r < reps; ++r) {
        const LoopResult lr = run_loop(*p, r % 2, w, no_cpu, no_cpu);
        if (lr.wall < best.wall) best = lr;
      }
      best_gpu_only = std::min(best_gpu_only, best.wall);
      std::printf(
          "  %s N=%d: wall %.2f ms, GPU first start..last end %.2f ms, sum of command-buffer GPU times "
          "%.2f ms, %.1f ns/item, %.0f M items/s, CPU in submit %.2f ms (%.1f%% of wall)\n",
          p == &pipe ? "direct  " : "indirect", w, best.wall * 1e3, best.gpu_span * 1e3, best.gpu_sum * 1e3,
          best.wall / double(items[2]) * 1e9, double(items[2]) / best.wall * 1e-6, best.cpu_busy * 1e3,
          100 * best.cpu_busy / best.wall);
    }

  // ---- 5. Overlap headroom ----
  std::printf("\n-- 5. overlap: CPU work between submissions, 3 in flight (min wall over %d reps)\n", reps);
  const double gpu_per_chunk = best_gpu_only / C;
  for (double frac : {0.5, 0.9, 1.0, 1.5}) {
    const double x = frac * gpu_per_chunk;  // CPU seconds per chunk, half before submit, half after wait
    auto td = [&](int) { spin_for(0.5 * x); };
    auto bu = [&](int) { spin_for(0.5 * x); };
    double best = 1e9;
    for (int r = 0; r < reps; ++r) best = std::min(best, run_loop(pipe, r % 2, 3, td, bu).wall);
    const double ideal = std::max(best_gpu_only, C * x);
    std::printf(
        "  spin %.0f%% of GPU/chunk (%.2f ms/chunk, CPU total %.1f ms): wall %.2f ms, ideal %.2f ms, serial "
        "%.2f ms -> %.0f%% of the CPU time hidden\n",
        frac * 100, x * 1e3, C * x * 1e3, best * 1e3, ideal * 1e3, (best_gpu_only + C * x) * 1e3,
        100 * (best_gpu_only + C * x - best) / std::min(C * x, best_gpu_only));
  }
  {
    // Real memory traffic: multithreaded reach writes before submit and cfv reads after wait.
    for (int trav = 0; trav < 2; ++trav) {
      double cpu_only = 1e9, piped = 1e9, gpu_loaded = 1e9, cpu_loaded = 1e9;
      for (int r = 0; r < reps; ++r) {
        const double a = host_time_seconds();
        for (int c = 0; c < C; ++c) spot.write_reach(c, trav), spot.read_cfv(c, trav);
        cpu_only = std::min(cpu_only, host_time_seconds() - a);
        const LoopResult lr = run_loop(
            pipe, trav, 3, [&](int c) { spot.write_reach(c, trav); }, [&](int c) { spot.read_cfv(c, trav); });
        if (lr.wall < piped) piped = lr.wall, gpu_loaded = lr.gpu_sum, cpu_loaded = lr.cpu_work;
      }
      std::printf(
          "  trav %d, terminal-row traffic (all cores): CPU alone %.2f ms, GPU alone %.2f ms, pipelined "
          "%.2f ms (serial %.2f, ideal %.2f)\n"
          "          under overlap: CPU work %.2f ms (%+.0f%%), command-buffer GPU time %.2f ms (%+.0f%% vs "
          "1 in "
          "flight idle)\n",
          trav, cpu_only * 1e3, best_gpu_only * 1e3, piped * 1e3, (cpu_only + best_gpu_only) * 1e3,
          std::max(cpu_only, best_gpu_only) * 1e3, cpu_loaded * 1e3, 100 * (cpu_loaded / cpu_only - 1),
          gpu_loaded * 1e3, 100 * (gpu_loaded / idle_gpu[trav][2] - 1));
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string which = "both";
  int reps = 5;
  bool small = false;
  int chunk = 4;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--spot") && i + 1 < argc)
      which = argv[++i];
    else if (!std::strcmp(argv[i], "--reps") && i + 1 < argc)
      reps = std::max(1, std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--small"))
      small = true;
    else if (!std::strcmp(argv[i], "--chunk") && i + 1 < argc)
      chunk = std::max(1, std::atoi(argv[++i]));
    else {
      std::fprintf(stderr,
                   "usage: gpu_pipeline_bench [--spot iso|rainbow|both] [--reps N] [--small] [--chunk N]\n");
      return 2;
    }
  }
  try {
    metal::Context ctx;
    std::printf("%s\n%s tree, chunk_size %d, scratch_ring 3\n", ctx.description().c_str(),
                small ? "PLAN §3a small" : "PLAN §3a large", chunk);
    if (which == "iso" || which == "both") {
      Spot s("QsJh2h", "QsJh2h", true, small, chunk);
      bench_spot(ctx, s, reps);
    }
    if (which == "rainbow" || which == "both") {
      Spot s("QsJh2d", "QsJh2d", false, small, chunk);
      bench_spot(ctx, s, reps);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}
