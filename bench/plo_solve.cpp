// plo_solve: the K-card exact engine (PL4, docs/design/pl4.md §8): terminal-kernel throughput and OmahaSolver runs.
//
//   plo_solve --kernels [--k 4] [--hands N] [--reps R] [--board CARDS]
//       k_fold / k_showdown on one river board, both lists of N hands (0 = every live hand), random reach with
//       20% zeros: ns per (traverser hand, terminal), best of R calls each. --lanes L (PL4k) also times
//       k_terminals with L distinct reach rows (fold-only and showdown-only batches) and checks its outputs bitwise;
//       --copy-ids: the showdown order with its own copy of the subset ids (TerminalScratch::copy_ids).
//   plo_solve [--k 4] [--board CARDS] [--hands N] [--pot P] [--stack S] [--bet SIZES] [--raise SIZES]
//             [--iters N] [--check-every N] [--threads T] [--seed S]
//       Pot-limit tree from the board's street (3, 4 or 5 cards), N random hands per side (0 = every live hand,
//       weight 1), DCFR for --iters iterations with the exploitability every --check-every: ms per iteration,
//       memory, exploitability (% pot). --no-batch: PL4's one-terminal-per-call kernels (PL4k's A/B);
//       --hash: the state hash (regrets, cumulative strategies, best-response values) after the run.
//   plo_solve --smoke     a few iterations of a small PLO4 river and turn (CTest).
//
// PL4g (docs/design/pl4g.md), CUDA builds only:
//   --gpu            solves with the CUDA terminal backend (river and turn roots; flop roots stay on the CPU);
//                    with --kernels: the GPU kernel's time on the same board next to the CPU kernels'.
//   --gpu-check      as --gpu, and every batch is also evaluated by the CPU kernels: gate K2 (pl4g.md §3.3) on
//                    every output, reported per traversal kind at the end.
//   --offload-boards N, --gpu-threads N, --gpu-blocks N, --gpu-split N, --gpu-shared N: batch and kernel shape.

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/thread_pool.hpp"

#if GPUSOLVER_HAS_CUDA
#include <cmath>

#include "cuda/omaha_backend.hpp"
#include "cuda/omaha_k2_bound.hpp"  // the K2 bound
#endif

using namespace gs;
using Clock = std::chrono::steady_clock;

namespace {

double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

// --gpu-check's record (gate K2 over every output of every batch).
struct CheckStats {
  size_t outputs = 0, bitwise = 0, tasks = 0, batches = 0;
  double worst_ratio = 0, worst_rel = 0;  // max |gpu - cpu| / bound; max |gpu - cpu| / max_i |cpu_i| per task
};

// --gpu's backend time by call kind: batches (several tasks) and single-task calls (a turn root's turn-street folds,
// pl4g.md §3.2), each including the copies and the synchronization.
struct TimeStats {
  size_t batch_calls = 0, single_calls = 0;
  double batch_s = 0, single_s = 0;
};

struct GpuOpts {
  bool on = false, check = false;
  int offload_boards = 16;
#if GPUSOLVER_HAS_CUDA
  cuda::OmahaCudaOptions cuda;
#endif
};

#if GPUSOLVER_HAS_CUDA
// --gpu-check: the CUDA backend, with every batch also evaluated by the CPU kernels and compared (gate K2).
class CheckedTerminals final : public OmahaTerminalBackend {
 public:
  using Stats = CheckStats;
  CheckedTerminals(const OmahaTerminalSetup& s, const cuda::OmahaCudaOptions& o, Stats* st)
      : s_(s), gpu_(cuda::make_omaha_terminals(s, o)), cpu_(make_cpu_omaha_terminals(s)), st_(st) {}
  const char* name() const override { return "cuda+check"; }
  float* host_rows(int which, size_t floats) override { return gpu_->host_rows(which, floats); }
  void set_pool(ThreadPool* p) override {
    s_.pool = p;
    cpu_->set_pool(p);
  }
  void evaluate(int trav, const float* reach, size_t rf, float* out, size_t of,
                std::span<const OmahaTerminalTask> tasks) override {
    gpu_->evaluate(trav, reach, rf, out, of, tasks);
    if (ref_.size() < of) ref_.resize(of);
    cpu_->evaluate(trav, reach, rf, ref_.data(), of, tasks);
    const HandSet& th = *s_.hands[trav];
    const HandSet& oh = *s_.hands[1 - trav];
    const int k = th.k, nt = th.size(), no = oh.size();
    std::vector<Stats> part(tasks.size());
    s_.pool->parallel_for(0, tasks.size(), 1, [&](size_t t, int) {
      const OmahaTerminalTask& tk = tasks[t];
      const float* r = reach + tk.reach_off;
      const bool sd = tk.kind == kOmahaShowdown;
      const uint8_t* go = sd ? s_.ranks->groups(1 - trav, int(tk.river)) : nullptr;
      int S = 0;
      double sum = 0;
      cuda::omaha_fixed_scale(r, no, [&](int j) {
        return sd ? go[j] != OmahaRiverRanks::kBlocked : (oh.masks[size_t(j)] & tk.board) == 0;
      }, &S, &sum);
      Stats& p = part[t];
      double big = 0, worst = 0;
      for (int i = 0; i < nt; ++i) {
        const float g = out[tk.out_off + size_t(i)], c = ref_[tk.out_off + size_t(i)];
        const double d = std::fabs(double(g) - double(c));
        const double bound = cuda::omaha_k2_bound(g, c, tk.payoff, tk.rake_pay, no, k, S, sum);
        ++p.outputs;
        p.bitwise += std::bit_cast<uint32_t>(g) == std::bit_cast<uint32_t>(c) || (g == 0.f && c == 0.f);
        p.worst_ratio = std::max(p.worst_ratio, bound > 0 ? d / bound : (d > 0 ? 1e30 : 0.0));
        big = std::max(big, std::fabs(double(c)));
        worst = std::max(worst, d);
      }
      p.worst_rel = big > 0 ? worst / big : worst;
    });
    ++st_->batches;
    for (const Stats& p : part) {
      ++st_->tasks;
      st_->outputs += p.outputs;
      st_->bitwise += p.bitwise;
      st_->worst_ratio = std::max(st_->worst_ratio, p.worst_ratio);
      st_->worst_rel = std::max(st_->worst_rel, p.worst_rel);
    }
  }
  size_t host_bytes() const override { return gpu_->host_bytes() + cpu_->host_bytes() + ref_.size() * 4; }
  size_t device_bytes() const override { return gpu_->device_bytes(); }
  const OmahaTerminalBackend& gpu() const { return *gpu_; }

 private:
  OmahaTerminalSetup s_;
  std::unique_ptr<OmahaTerminalBackend> gpu_, cpu_;
  std::vector<float> ref_;
  Stats* st_;
};

// --gpu: the CUDA backend with each evaluate() timed (TimeStats).
class TimedTerminals final : public OmahaTerminalBackend {
 public:
  TimedTerminals(const OmahaTerminalSetup& s, const cuda::OmahaCudaOptions& o, TimeStats* st)
      : gpu_(cuda::make_omaha_terminals(s, o)), st_(st) {}
  const char* name() const override { return "cuda"; }
  float* host_rows(int which, size_t floats) override { return gpu_->host_rows(which, floats); }
  void evaluate(int trav, const float* reach, size_t rf, float* out, size_t of,
                std::span<const OmahaTerminalTask> tasks) override {
    const auto a = Clock::now();
    gpu_->evaluate(trav, reach, rf, out, of, tasks);
    const double t = secs(a, Clock::now());
    if (tasks.size() == 1) {
      ++st_->single_calls;
      st_->single_s += t;
    } else {
      ++st_->batch_calls;
      st_->batch_s += t;
    }
  }
  size_t host_bytes() const override { return gpu_->host_bytes(); }
  size_t device_bytes() const override { return gpu_->device_bytes(); }
  const OmahaTerminalBackend& gpu() const { return *gpu_; }

 private:
  std::unique_ptr<OmahaTerminalBackend> gpu_;
  TimeStats* st_;
};
#endif

// Sets the solver options' terminal backend from the flags; false (with a message) if the GPU was asked for and
// cannot be used.
bool set_backend(const GpuOpts& g, OmahaSolverOptions& o, CheckStats* stats, TimeStats* times = nullptr) {
  o.offload_boards = g.offload_boards;
  if (!g.on) return true;
#if GPUSOLVER_HAS_CUDA
  std::string why;
  if (!cuda::omaha_terminal_factory(g.cuda, &why)) {
    std::fprintf(stderr, "--gpu: %s\n", why.c_str());
    return false;
  }
  if (g.check) {
    const cuda::OmahaCudaOptions co = g.cuda;
    o.terminals = [co, stats](const OmahaTerminalSetup& s) {
      return std::unique_ptr<OmahaTerminalBackend>(std::make_unique<CheckedTerminals>(s, co, stats));
    };
  } else if (times) {
    const cuda::OmahaCudaOptions co = g.cuda;
    o.terminals = [co, times](const OmahaTerminalSetup& s) {
      return std::unique_ptr<OmahaTerminalBackend>(std::make_unique<TimedTerminals>(s, co, times));
    };
  } else {
    o.terminals = cuda::omaha_terminal_factory(g.cuda);
  }
  return true;
#else
  (void)o;
  (void)stats;
  (void)times;
  std::fprintf(stderr, "--gpu needs a CUDA build (-DGPUSOLVER_ENABLE_CUDA=ON)\n");
  return false;
#endif
}

HandSet make_set(int k, CardMask dead, int n, std::mt19937_64& rng) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::vector<float> w;
  if (n > 0 && size_t(n) < all.size()) {
    std::shuffle(all.begin(), all.end(), rng);
    all.resize(size_t(n));
    std::uniform_real_distribution<float> u(0.05f, 1.f);
    for (size_t i = 0; i < all.size(); ++i) w.push_back(u(rng));
  } else {
    w.assign(all.size(), 1.f);
  }
  return make_hand_set(k, all, w);
}

// Solves: k = 2 is hold'em (the PV1 engine), 4..6 Omaha; k = 3 has no variant (kernels only).
Variant variant_of(int k) {
  return k == 2 ? Variant::kNlhe : k == 4 ? Variant::kPlo4 : k == 5 ? Variant::kPlo5 : Variant::kPlo6;
}

int run_kernels(int k, const std::vector<Card>& board, int n, int reps, uint64_t seed, int lanes,
                bool copy_ids, const GpuOpts& g) {
  if (board.size() != 5) {
    std::fprintf(stderr, "--kernels needs a river board\n");
    return 2;
  }
  std::mt19937_64 rng(seed);
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const auto t0 = Clock::now();
  const HandSet h0 = make_set(k, bm, n, rng), h1 = make_set(k, bm, n, rng);
  const SubsetIndex ix(h0, h1);
  const OmahaRiverRanks rk(true, h0, h1, {{board[0], board[1], board[2], board[3], board[4]}});
  const auto t1 = Clock::now();
  std::vector<float> reach(size_t(h1.size())), out(size_t(h0.size()));
  std::uniform_real_distribution<float> u(0.f, 1.f);
  for (float& r : reach) r = u(rng) < 0.2f ? 0.f : u(rng);
  TerminalScratch ts;
  ts.reserve(ix.num_bins(), h0.size(), h1.size());
  double best_f = 1e30, best_s = 1e30;
  for (int r = 0; r < reps; ++r) {
    auto a = Clock::now();
    k_fold(ix, h0, h1, 0, bm, reach.data(), 1.0, out.data(), ts);
    auto b = Clock::now();
    k_showdown(ix, rk, 0, 0, reach.data(), 1.0, 0.0, out.data(), ts);
    auto c = Clock::now();
    best_f = std::min(best_f, secs(a, b));
    best_s = std::min(best_s, secs(b, c));
  }
  std::printf("RESULT kernels k=%d hands=%d/%d bins=%u groups=%d setup_s=%.3f fold_ms=%.3f showdown_ms=%.3f "
              "fold_ns_per_hand=%.2f showdown_ns_per_hand=%.2f\n",
              k, h0.size(), h1.size(), ix.num_bins(), rk.num_groups(0), secs(t0, t1), best_f * 1e3, best_s * 1e3,
              best_f * 1e9 / h0.size(), best_s * 1e9 / h0.size());
  int rc = 0;
  if (lanes > 0) {
    // PL4k (docs/design/pl4k.md §5): k_terminals with L distinct reach rows; fold-only and showdown-only
    // batches, ns per (traverser hand, terminal); outputs checked bitwise against k_fold / k_showdown.
    std::vector<std::vector<float>> rows(size_t(lanes), std::vector<float>(size_t(h1.size())));
    std::vector<std::vector<float>> outs(size_t(lanes), std::vector<float>(size_t(h0.size())));
    for (auto& row : rows)
      for (float& r : row) r = u(rng) < 0.2f ? 0.f : u(rng);
    auto batch = [&](bool showdown) {
      std::vector<TerminalTask> t(static_cast<size_t>(lanes));
      for (int l = 0; l < lanes; ++l)
        t[size_t(l)] = {rows[size_t(l)].data(), outs[size_t(l)].data(), 0.5 + 0.1 * l, 0.0, showdown};
      return t;
    };
    const auto tf = batch(false), tsd = batch(true);
    TerminalScratch bs;
    bs.copy_ids = copy_ids;
    bs.reserve_batch(ix, h0.size(), h1.size(), lanes, lanes, true);
    const auto c0 = Clock::now();
    k_terminals(ix, h0, h1, &rk, 0, 0, bm, tsd, bs);  // builds the showdown order
    const double cold = secs(c0, Clock::now());
    double bf = 1e30, bsd = 1e30;
    for (int r = 0; r < reps; ++r) {
      auto a = Clock::now();
      k_terminals(ix, h0, h1, &rk, 0, 0, bm, tf, bs);
      auto b = Clock::now();
      k_terminals(ix, h0, h1, &rk, 0, 0, bm, tsd, bs);
      auto c = Clock::now();
      bf = std::min(bf, secs(a, b));
      bsd = std::min(bsd, secs(b, c));
    }
    // Bitwise check against the single-terminal kernels.
    bool same = true;
    for (int pass = 0; pass < 2; ++pass) {
      const auto& tasks = pass == 0 ? tf : tsd;
      k_terminals(ix, h0, h1, &rk, 0, 0, bm, tasks, bs);
      for (int l = 0; l < lanes; ++l) {
        if (pass == 0)
          k_fold(ix, h0, h1, 0, bm, rows[size_t(l)].data(), tasks[size_t(l)].payoff, out.data(), ts);
        else
          k_showdown(ix, rk, 0, 0, rows[size_t(l)].data(), tasks[size_t(l)].payoff, 0.0, out.data(), ts);
        same = same && std::memcmp(out.data(), outs[size_t(l)].data(), out.size() * sizeof(float)) == 0;
      }
    }
    const double per = 1e9 / (double(h0.size()) * lanes);
    std::printf(
        "RESULT lanes k=%d lanes=%d cap=%d copy_ids=%d fold_ms=%.3f showdown_ms=%.3f showdown_cold_ms=%.3f "
        "fold_ns_per_hand_terminal=%.2f showdown_ns_per_hand_terminal=%.2f order_ms=%.3f bitwise=%d\n",
        k, lanes, terminal_lane_cap(k), copy_ids ? 1 : 0, bf * 1e3, bsd * 1e3, cold * 1e3, bf * per,
        bsd * per, (cold - bsd) * 1e3, same ? 1 : 0);
    if (!same) rc = 1;
  }
  if (!g.on) return rc;
#if GPUSOLVER_HAS_CUDA
  // The GPU kernel on the same board: one fold, one showdown, then batches of 16 of each (one launch each), the
  // reach copied in and the outputs copied back every time; outputs compared with the CPU kernels.
  std::vector<float> cpu_f(out.size()), cpu_s(out.size());
  k_fold(ix, h0, h1, 0, bm, reach.data(), 1.0, cpu_f.data(), ts);
  k_showdown(ix, rk, 0, 0, reach.data(), 1.0, 0.0, cpu_s.data(), ts);
  ThreadPoolOptions po;
  po.num_threads = 1;
  ThreadPool pool(po);
  OmahaTerminalSetup setup;
  setup.hands[0] = &h0;
  setup.hands[1] = &h1;
  setup.subsets = &ix;
  setup.ranks = &rk;
  setup.pool = &pool;
  auto be = cuda::make_omaha_terminals(setup, g.cuda);
  const cuda::OmahaCudaShape sh = cuda::omaha_terminals_shape(*be);
  const size_t rs = reach.size(), os = out.size();
  auto time_batch = [&](uint32_t kind, int count, double* best, size_t* equal) {
    float* R = be->host_rows(0, rs * size_t(count));
    for (int c = 0; c < count; ++c) std::copy(reach.begin(), reach.end(), R + size_t(c) * rs);
    float* O = be->host_rows(1, os * size_t(count));
    std::vector<OmahaTerminalTask> tasks(static_cast<size_t>(count));
    for (int c = 0; c < count; ++c) {
      tasks[size_t(c)].reach_off = uint64_t(size_t(c) * rs);
      tasks[size_t(c)].out_off = uint64_t(size_t(c) * os);
      tasks[size_t(c)].board = bm;
      tasks[size_t(c)].payoff = 1.0;
      tasks[size_t(c)].kind = kind;
    }
    *best = 1e30;
    for (int r = 0; r < std::max(reps, 2); ++r) {
      const auto a = Clock::now();
      be->evaluate(0, R, rs * size_t(count), O, os * size_t(count), tasks);
      *best = std::min(*best, secs(a, Clock::now()));
    }
    const std::vector<float>& want = kind == kOmahaShowdown ? cpu_s : cpu_f;
    *equal = 0;
    for (size_t i = 0; i < os; ++i) *equal += std::bit_cast<uint32_t>(O[i]) == std::bit_cast<uint32_t>(want[i]);
  };
  double f1, s1, f16, s16;
  size_t ef, es, e2, e3;
  time_batch(kOmahaFold, 1, &f1, &ef);
  time_batch(kOmahaShowdown, 1, &s1, &es);
  time_batch(kOmahaFold, 16, &f16, &e2);
  time_batch(kOmahaShowdown, 16, &s16, &e3);
  std::printf("RESULT gpu_kernels k=%d hands=%d/%d threads=%d blocks=%d shared_bins=%u num_bins=%u fold_ms=%.3f "
              "showdown_ms=%.3f fold16_ms=%.3f showdown16_ms=%.3f fold16_ns_per_hand=%.2f "
              "showdown16_ns_per_hand=%.2f bitwise_cpu_fold=%.4f bitwise_cpu_showdown=%.4f\n",
              k, h0.size(), h1.size(), sh.threads, sh.blocks, sh.shared_bins, sh.num_bins, f1 * 1e3, s1 * 1e3,
              f16 * 1e3, s16 * 1e3, f16 * 1e9 / (16.0 * h0.size()), s16 * 1e9 / (16.0 * h0.size()),
              double(ef) / double(os), double(es) / double(os));
  return rc;
#else
  std::fprintf(stderr, "--gpu needs a CUDA build\n");
  return 2;
#endif
}

TreeConfig pl_config(Street st, int pot, int stack, const std::string& bet, const std::string& raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s) c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

// FNV-1a over every regret and cumulative-strategy row and the best-response values (pl4v.md's state_hash).
uint64_t state_hash(OmahaSolver& s) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) {
    for (int b = 0; b < 8; ++b) {
      h ^= (x >> (8 * b)) & 0xFF;
      h *= 1099511628211ull;
    }
  };
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& nd = s.tree().node(r.node);
    const size_t len = size_t(nd.num_children) * size_t(s.row_stride(nd.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) mix(std::bit_cast<uint32_t>(row[i]));
  }
  const auto br = s.best_response_values();
  mix(std::bit_cast<uint64_t>(br[0]));
  mix(std::bit_cast<uint64_t>(br[1]));
  return h;
}

int run_solve(int k, const std::vector<Card>& board, int n, int pot, int stack, const std::string& bet,
              const std::string& raise, int iters, int check_every, int threads, uint64_t seed,
              bool quiet = false, const GpuOpts& g = {}, bool batch = true, bool hash = false) {
  const Street st = board.size() == 3 ? Street::kFlop : board.size() == 4 ? Street::kTurn : Street::kRiver;
  const ActionTree tree(pl_config(st, pot, stack, bet, raise));
  std::mt19937_64 rng(seed);
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const auto t0 = Clock::now();
  std::array<HandSet, 2> hs = {make_set(k, bm, n, rng), make_set(k, bm, n, rng)};
  OmahaSolverOptions o;
  o.num_threads = threads;
  o.batch_terminals = batch;
  CheckStats chk;
  TimeStats times;
  if (!set_backend(g, o, &chk, &times)) return 2;
  OmahaSolver s(tree, board, hs, variant_of(k), o);
  const auto t1 = Clock::now();
  if (!quiet && g.on) {
    if (!s.offload()) std::printf("terminals: cpu (flop roots do not offload)\n");
#if GPUSOLVER_HAS_CUDA
    else {
      const auto* chk = dynamic_cast<const CheckedTerminals*>(s.offload());
      const auto* tim = dynamic_cast<const TimedTerminals*>(s.offload());
      const cuda::OmahaCudaShape sh =
          cuda::omaha_terminals_shape(chk ? chk->gpu() : tim ? tim->gpu() : *s.offload());
      std::printf("terminals: %s, %d threads x %d blocks, %u bins (%u shared), %d boards per batch, device %.1f MB\n",
                  s.offload()->name(), sh.threads, sh.blocks, sh.num_bins, sh.shared_bins, g.offload_boards,
                  double(s.offload()->device_bytes()) / 1e6);
    }
#endif
  }
  if (!quiet)
    std::printf("spot: k=%d street=%d hands=%d/%d nodes=%zu threads=%d strategy_MB=%.1f memory_MB=%.1f setup_s=%.2f\n",
                k, street_index(st), s.num_hands(0), s.num_hands(1), tree.size(), s.num_threads(),
                double(s.strategy_bytes()) / 1e6, double(s.memory_bytes()) / 1e6, secs(t0, t1));
  if (!quiet && s.offload())  // the batched pass's host rows (allocated at construction) and the estimate's total
    std::printf("offload: host rows %.1f MB, memory %.1f MB, estimate %.1f MB\n", double(s.memory().offload) / 1e6,
                double(s.memory_bytes()) / 1e6, double(s.memory_at_threads(s.num_threads()).total()) / 1e6);
  double solve_s = 0, expl = 0;
  while (int(s.iterations()) < iters) {
    const int step = std::min(check_every, iters - int(s.iterations()));
    const auto a = Clock::now();
    s.iterate(step);
    solve_s += secs(a, Clock::now());
    expl = s.exploitability_pct();
    if (!quiet)
      std::printf("  it %u: exploitability %.4f%% pot, %.1f ms/it\n", s.iterations(), expl,
                  1e3 * solve_s / s.iterations());
  }
  std::printf(
      "RESULT solve k=%d street=%d hands=%d/%d threads=%d terminals=%s batch=%d iters=%u ms_per_it=%.2f "
      "expl_pct=%.5f memory_MB=%.1f\n",
      k, street_index(st), s.num_hands(0), s.num_hands(1), s.num_threads(),
      s.offload() ? s.offload()->name() : "cpu", batch && !s.offload() ? 1 : 0, s.iterations(),
      1e3 * solve_s / std::max(1u, s.iterations()), expl, double(s.memory_bytes()) / 1e6);
  if (hash) std::printf("RESULT hash %016llx expl_bits=%a\n", (unsigned long long)state_hash(s), expl);
  if (g.on && !g.check && s.offload())
    std::printf("RESULT gpu_time batch_calls=%zu batch_ms=%.1f single_calls=%zu single_ms=%.1f (all iterations and "
                "exploitability checks)\n",
                times.batch_calls, 1e3 * times.batch_s, times.single_calls, 1e3 * times.single_s);
  if (g.check)
    std::printf("RESULT gpu_check batches=%zu tasks=%zu outputs=%zu bitwise_pct=%.4f worst_ratio=%.3g "
                "worst_rel=%.3g pass=%d\n",
                chk.batches, chk.tasks, chk.outputs, 100.0 * double(chk.bitwise) / double(std::max<size_t>(chk.outputs, 1)),
                chk.worst_ratio, chk.worst_rel, chk.worst_ratio <= 1.0 ? 1 : 0);
  return g.check && chk.worst_ratio > 1.0 ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  int k = 4, n = 0, reps = 5, lanes = 0, pot = 100, stack = 1000, iters = 200, check_every = 50, threads = 0;
  uint64_t seed = 1;
  std::string board_s = "Th8h4s3c2h", bet = "50%,pot", raise = "pot";
  bool kernels = false, smoke = false, batch = true, hash = false, copy_ids = false;
  GpuOpts g;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--kernels") kernels = true;
    else if (a == "--smoke") smoke = true;
    else if (a == "--no-batch") batch = false;
    else if (a == "--hash") hash = true;
    else if (a == "--copy-ids") copy_ids = true;
    else if (a == "--k") k = std::atoi(next().c_str());
    else if (a == "--hands") n = std::atoi(next().c_str());
    else if (a == "--reps") reps = std::atoi(next().c_str());
    else if (a == "--lanes") lanes = std::atoi(next().c_str());
    else if (a == "--board") board_s = next();
    else if (a == "--pot") pot = std::atoi(next().c_str());
    else if (a == "--stack") stack = std::atoi(next().c_str());
    else if (a == "--bet") bet = next();
    else if (a == "--raise") raise = next();
    else if (a == "--iters") iters = std::atoi(next().c_str());
    else if (a == "--check-every") check_every = std::atoi(next().c_str());
    else if (a == "--threads") threads = std::atoi(next().c_str());
    else if (a == "--seed") seed = std::strtoull(next().c_str(), nullptr, 10);
    else if (a == "--gpu") g.on = true;
    else if (a == "--gpu-check") g.on = g.check = true;
    else if (a == "--offload-boards") g.offload_boards = std::max(1, std::atoi(next().c_str()));
#if GPUSOLVER_HAS_CUDA
    else if (a == "--gpu-threads") g.cuda.threads = std::atoi(next().c_str());
    else if (a == "--gpu-blocks") g.cuda.blocks = std::atoi(next().c_str());
    else if (a == "--gpu-split") g.cuda.split = std::atoi(next().c_str());
    else if (a == "--gpu-shared") g.cuda.shared_bins = uint32_t(std::atoi(next().c_str()));
#endif
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (smoke) {
    int rc = run_solve(4, *parse_cards("Kh9h4c2d7h"), 300, 100, 500, "pot", "pot", 4, 2, 2, 1, true);
    rc |= run_solve(4, *parse_cards("Qd8s5s2h"), 60, 60, 300, "pot", "", 2, 2, 3, 1, true);
    rc |= run_solve(2, *parse_cards("Kh9h4c2d7h"), 60, 100, 500, "pot", "pot", 2, 2, 1, 1, true);  // hold'em, K = 2
    return rc;
  }
  const auto board = parse_cards(board_s);
  if (!board || board->size() < 3 || board->size() > 5 || k < 2 || k > 6) {
    std::fprintf(stderr, "bad --board or --k\n");
    return 2;
  }
  if (kernels) return run_kernels(k, *board, n, reps, seed, lanes, copy_ids, g);
  if (k == 3) {
    std::fprintf(stderr, "--k 3 is for --kernels only (no 3-card variant to solve)\n");
    return 2;
  }
  return run_solve(k, *board, n, pot, stack, bet, raise, iters, std::max(1, check_every), threads, seed,
                   false, g, batch, hash);
}
