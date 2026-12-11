// PL4g (docs/design/pl4g.md): the CUDA Omaha terminal kernel and its backend for the exact K-card engine.
//   K1  kernel = the host fixed-point model, bit for bit, over K, rules, boards, reach shapes and launch shapes;
//   K2  kernel vs the CPU kernels (k_fold / k_showdown) within §3.3's bound;
//   E2  OmahaSolver with the CUDA backend: exploitability curves against the CPU engine (river and turn roots);
//   E3  determinism: repeated runs, thread counts and kernel shapes give equal bits.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "cuda/omaha_backend.hpp"
#include "cuda/omaha_kernels.h"
#include "cuda/omaha_launch.h"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/thread_pool.hpp"
#include "omaha_fixed_model.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

static_assert(sizeof(GsOmahaTask) == sizeof(OmahaTerminalTask));

namespace {

CardMask mask_of_cards(const std::vector<Card>& b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

HandSet pick(int k, const std::vector<HoleCards>& pool, int n, std::mt19937_64& rng) {
  std::vector<HoleCards> all = pool;
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(all.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(all.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(k, all, w);
}

// Reach row shapes: 0 uniform (0, 1] with 20% zeros; 1 log-uniform over 1e-30..1 with 30% zeros; 2 one nonzero
// hand; 3 all zero; 4 subnormal only (1e-45..1.1e-38, the quantization's ex == 0 branch, large S) with 20% zeros;
// 5 log-uniform over 1e-30..1e30 with 15% +0 and 15% -0.0, and three hands at 1e36..1e37 (S near -70: a -0.0
// read as 2^23 x 2^(106 + S) would add 2^58 or so to its bins).
constexpr int kReachShapes = 6;
std::vector<float> reach_row(int n, int shape, std::mt19937_64& rng) {
  std::vector<float> r(size_t(n), 0.f);
  std::uniform_real_distribution<double> u(0.0, 1.0);
  if (shape == 2 && n > 0) {
    r[size_t(rng() % uint64_t(n))] = float(u(rng)) + 1e-3f;
    return r;
  }
  if (shape == 3) return r;
  for (float& x : r) {
    const double z = u(rng);
    if (shape == 0) x = z < 0.2 ? 0.f : float(u(rng));
    else if (shape == 1) x = z < 0.3 ? 0.f : float(std::pow(10.0, -30.0 * u(rng)));
    else if (shape == 4) x = z < 0.2 ? 0.f : std::max(float(1.1e-38 * u(rng)), std::numeric_limits<float>::denorm_min());
    else x = z < 0.15 ? 0.f : z < 0.3 ? -0.f : float(std::pow(10.0, 60.0 * u(rng) - 30.0));
  }
  if (shape == 5 && n > 0)
    for (int h = 0; h < 3; ++h) r[size_t(rng() % uint64_t(n))] = float(std::pow(10.0, 36.0 + u(rng)));
  return r;
}

struct KernelStats {
  size_t outputs = 0, bitwise_cpu = 0;
  double worst_ratio = 0;  // max |gpu - cpu| / bound
};

// One kernel case: hands over a flop, several river boards (rank tables), tasks of every kind on random reach
// rows; evaluated by the CUDA backend under each launch shape, compared with the model (bits) and the CPU kernels.
void kernel_case(int k, bool exactly_two, const char* flop_s, int n, int rivers, uint64_t seed,
                 const std::vector<cuda::OmahaCudaOptions>& shapes, KernelStats& st) {
  std::mt19937_64 rng(seed);
  const std::vector<Card> flop = *parse_cards(flop_s);
  const CardMask fm = mask_of_cards(flop);
  std::vector<HoleCards> pool;
  {
    const HandSpace space(k);
    space.for_each_live(fm, [&](HandIndex, const HoleCards& h) { pool.push_back(h); });
    std::shuffle(pool.begin(), pool.end(), rng);
    pool.resize(std::min(pool.size(), size_t(n) * 3 / 2));
  }
  const HandSet h0 = pick(k, pool, n, rng), h1 = pick(k, pool, n - n / 7, rng);
  const SubsetIndex ix(h0, h1);
  std::vector<int> deck;
  for (int c = 0; c < kNumCards; ++c)
    if (!(fm & card_bit(Card(c)))) deck.push_back(c);
  std::vector<std::array<Card, 5>> boards;
  for (int b = 0; b < rivers; ++b) {
    std::shuffle(deck.begin(), deck.end(), rng);
    boards.push_back({flop[0], flop[1], flop[2], Card(deck[0]), Card(deck[1])});
  }
  const OmahaRiverRanks rk(exactly_two, h0, h1, boards);
  ThreadPoolOptions po;
  po.num_threads = 1;
  ThreadPool pool1(po);
  OmahaTerminalSetup setup;
  setup.hands[0] = &h0;
  setup.hands[1] = &h1;
  setup.subsets = &ix;
  setup.ranks = &rk;
  setup.pool = &pool1;
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  TerminalScratch ts;
  for (int trav = 0; trav < 2; ++trav) {
    const HandSet& th = *hs[size_t(trav)];
    const HandSet& oh = *hs[size_t(1 - trav)];
    const size_t rs = size_t(oh.size()), os = size_t(th.size());
    // Tasks: per board a showdown unraked, a raked one, folds on the flop, turn and river; reach shapes rotate.
    std::vector<OmahaTerminalTask> tasks;
    std::vector<std::vector<float>> rows;
    for (int b = 0; b < rivers; ++b) {
      const CardMask full = rk.board_mask(b);
      const CardMask turn = fm | card_bit(boards[size_t(b)][3]);
      for (int v = 0; v < 5; ++v) {
        OmahaTerminalTask t;
        t.reach_off = rows.size() * rs;
        t.out_off = tasks.size() * os;
        t.payoff = (v & 1) ? -0.37 : 0.81;
        if (v <= 1) {
          t.kind = kOmahaShowdown;
          t.river = uint32_t(b);
          t.board = full;
          if (v == 1) t.rake_pay = -0.023;
        } else {
          t.board = v == 2 ? fm : v == 3 ? turn : full;
        }
        rows.push_back(reach_row(int(rs), int(tasks.size() % kReachShapes), rng));
        tasks.push_back(t);
      }
    }
    std::vector<float> want(tasks.size() * os), cpu(tasks.size() * os);
    for (size_t t = 0; t < tasks.size(); ++t) {
      const OmahaTerminalTask& tk = tasks[t];
      const float* r = rows[t].data();
      omaha_fixed_terminal(ix, th, oh, &rk, trav, tk, r, want.data() + tk.out_off);
      if (tk.kind == kOmahaShowdown)
        k_showdown(ix, rk, trav, int(tk.river), r, tk.payoff, tk.rake_pay, cpu.data() + tk.out_off, ts);
      else
        k_fold(ix, th, oh, trav, tk.board, r, tk.payoff, cpu.data() + tk.out_off, ts);
      // K2: the bound per output.
      const bool sd = tk.kind == kOmahaShowdown;
      const uint8_t* go = sd ? rk.groups(1 - trav, int(tk.river)) : nullptr;
      int S = 0;
      double sum = 0;
      omaha_fixed_scale(r, oh.size(), [&](int j) {
        return sd ? go[j] != OmahaRiverRanks::kBlocked : (oh.masks[size_t(j)] & tk.board) == 0;
      }, &S, &sum);
      for (size_t i = 0; i < os; ++i) {
        const float g = want[tk.out_off + i], c = cpu[tk.out_off + i];
        const double bound = omaha_k2_bound(g, c, tk.payoff, tk.rake_pay, oh.size(), k, S, sum);
        const double d = std::fabs(double(g) - double(c));
        ++st.outputs;
        st.bitwise_cpu += std::bit_cast<uint32_t>(g) == std::bit_cast<uint32_t>(c) || (g == 0.f && c == 0.f);
        st.worst_ratio = std::max(st.worst_ratio, bound > 0 ? d / bound : (d > 0 ? 1e30 : 0.0));
        if (d > bound) {
          std::printf("  K2 violated: k=%d trav=%d task %zu hand %zu gpu %.9g cpu %.9g bound %.3g\n", k, trav, t, i,
                      g, c, bound);
          CHECK(d <= bound);
          break;
        }
      }
    }
    for (const cuda::OmahaCudaOptions& o : shapes) {
      auto be = cuda::make_omaha_terminals(setup, o);
      float* R = be->host_rows(0, rows.size() * rs);
      for (size_t t = 0; t < rows.size(); ++t) std::copy(rows[t].begin(), rows[t].end(), R + t * rs);
      float* O = be->host_rows(1, tasks.size() * os);
      std::fill(O, O + tasks.size() * os, -12345.f);
      be->evaluate(trav, R, rows.size() * rs, O, tasks.size() * os, tasks);
      size_t bad = 0;
      for (size_t x = 0; x < want.size(); ++x) bad += std::bit_cast<uint32_t>(O[x]) != std::bit_cast<uint32_t>(want[x]);
      if (bad) {
        const cuda::OmahaCudaShape sh = cuda::omaha_terminals_shape(*be);
        std::printf("  K1: k=%d trav=%d threads %d blocks %d shared bins %u split %d: %zu of %zu outputs differ\n", k,
                    trav, sh.threads, sh.blocks, sh.shared_bins, o.split, bad, want.size());
        for (size_t x = 0; x < want.size(); ++x)
          if (std::bit_cast<uint32_t>(O[x]) != std::bit_cast<uint32_t>(want[x])) {
            std::printf("    first at task %zu hand %zu: gpu %.9g model %.9g\n", x / os, x % os, O[x], want[x]);
            break;
          }
      }
      CHECK_EQ(bad, size_t(0));
    }
  }
}

std::vector<cuda::OmahaCudaOptions> shapes_for(uint32_t some_shared) {
  std::vector<cuda::OmahaCudaOptions> v;
  cuda::OmahaCudaOptions a;  // automatic
  v.push_back(a);
  cuda::OmahaCudaOptions b;  // a few shared bins (the rest global), 3 blocks per task, few blocks
  b.threads = 64;
  b.blocks = 5;
  b.split = 3;
  b.shared_bins = some_shared;
  v.push_back(b);
  cuda::OmahaCudaOptions c;  // 1024 threads, one block, only the zero bin shared
  c.threads = 1024;
  c.blocks = 1;
  c.split = 1;
  c.shared_bins = 1;
  v.push_back(c);
  return v;
}

}  // namespace

TEST(cuda_omaha_kernel_vs_model_and_cpu) {
  KernelStats st;
  kernel_case(4, true, "Th8h4s", 900, 3, 1, shapes_for(97), st);
  kernel_case(2, false, "Kh9h4c", 400, 3, 2, shapes_for(13), st);  // hold'em rule at K = 2
  kernel_case(3, true, "As7d2c", 500, 2, 3, shapes_for(41), st);
  kernel_case(5, true, "Qs9d6c", 700, 2, 4, shapes_for(1009), st);
  kernel_case(6, true, "5h5d2c", 400, 2, 5, shapes_for(4001), st);
  kernel_case(4, true, "2c2d3c", 60, 4, 6, shapes_for(7), st);  // small lists, paired board
  std::printf("  K2: %zu outputs, %.4f%% bitwise equal to the CPU kernels, worst |gpu - cpu| / bound %.3g\n",
              st.outputs, 100.0 * double(st.bitwise_cpu) / double(std::max<size_t>(st.outputs, 1)), st.worst_ratio);
  CHECK(st.worst_ratio <= 1.0);
}

TEST(cuda_omaha_launch_validation) {
  GsOmahaParams p{};
  GsOmahaArgs a{};
  p.k = 4;
  p.num_bins = 10;
  p.shared_bins = 10;
  p.n_tasks = 1;
  p.split = 1;
  CHECK(cuda::launch_omaha_terminals(48, 1, p, a, nullptr) == cudaErrorInvalidValue);
  CHECK(cuda::launch_omaha_terminals(2048, 1, p, a, nullptr) == cudaErrorInvalidValue);
  CHECK(cuda::launch_omaha_terminals(128, 0, p, a, nullptr) == cudaErrorInvalidValue);
  p.k = 7;
  CHECK(cuda::launch_omaha_terminals(128, 1, p, a, nullptr) == cudaErrorInvalidValue);
  p.k = 4;
  p.shared_bins = 11;
  CHECK(cuda::launch_omaha_terminals(128, 1, p, a, nullptr) == cudaErrorInvalidValue);
  p.shared_bins = 10;
  p.split = 0;
  CHECK(cuda::launch_omaha_terminals(128, 1, p, a, nullptr) == cudaErrorInvalidValue);
  p.split = 1;
  p.n_tasks = 0;
  CHECK(cuda::launch_omaha_terminals(128, 1, p, a, nullptr) == cudaSuccess);  // nothing to do
}

// The backend's errors: a missing device is std::runtime_error; options the device cannot run (shared_bins above
// its shared memory) are std::invalid_argument, before anything is allocated.
TEST(cuda_omaha_backend_errors) {
  std::mt19937_64 rng(41);
  const std::vector<Card> board = *parse_cards("Th8h4s3c2h");
  std::vector<HoleCards> pool;
  HandSpace(4).for_each_live(mask_of_cards(board), [&](HandIndex, const HoleCards& h) { pool.push_back(h); });
  const HandSet h0 = pick(4, pool, 6000, rng), h1 = pick(4, pool, 6000, rng);
  const SubsetIndex ix(h0, h1);
  ThreadPoolOptions po;
  po.num_threads = 1;
  ThreadPool pool1(po);
  OmahaTerminalSetup setup;
  setup.hands[0] = &h0;
  setup.hands[1] = &h1;
  setup.subsets = &ix;
  setup.pool = &pool1;
  cuda::OmahaCudaOptions bad_device;
  bad_device.device = 99;
  bool runtime = false;
  try {
    (void)cuda::make_omaha_terminals(setup, bad_device);
  } catch (const std::runtime_error&) {
    runtime = true;
  }
  CHECK(runtime);
  cuda::OmahaCudaOptions all_shared;
  all_shared.shared_bins = 0xFFFFFFFFu;  // every bin in shared memory: 17k bins (139 KB) do not fit on current GPUs
  bool invalid = false, built = false;
  try {
    auto be = cuda::make_omaha_terminals(setup, all_shared);
    built = cuda::omaha_terminals_shape(*be).shared_bins == ix.num_bins();
  } catch (const std::invalid_argument&) {
    invalid = true;
  }
  std::printf("  %u bins, all shared: %s\n", ix.num_bins(), invalid ? "std::invalid_argument" : "fits");
  CHECK(invalid || built);
}

// ---------------------------------------------------------------------------
// The solver with the CUDA backend
// ---------------------------------------------------------------------------

namespace {

TreeConfig pl_config(Street st, int pot, int stack, const char* bet, const char* raise) {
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

HandSet random_set(int k, CardMask dead, int n, std::mt19937_64& rng) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  return pick(k, all, n, rng);
}

std::vector<uint32_t> state_bits(OmahaSolver& s) {
  std::vector<uint32_t> f;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) f.push_back(std::bit_cast<uint32_t>(row[i]));
  }
  for (double x : s.best_response_values()) {
    f.push_back(uint32_t(std::bit_cast<uint64_t>(x)));
    f.push_back(uint32_t(std::bit_cast<uint64_t>(x) >> 32));
  }
  return f;
}

// E2 + E3 on one spot: CPU engine (4 threads) vs CUDA backend (16 threads, batches of 16 boards, the automatic
// shape), exploitability every `every` iterations; a second CUDA run at 1 thread, batches of 48 boards and another
// kernel shape must give equal bits.
void solver_case(const TreeConfig& cfg, const char* board_s, Variant v, int n, int iters, int every, uint64_t seed) {
  const ActionTree tree(cfg);
  const std::vector<Card> board = *parse_cards(board_s);
  std::mt19937_64 rng(seed);
  const int k = hole_cards(v);
  const std::array<HandSet, 2> hs = {random_set(k, mask_of_cards(board), n, rng),
                                     random_set(k, mask_of_cards(board), n - n / 9, rng)};
  OmahaSolverOptions oc;
  oc.num_threads = 4;
  OmahaSolver cpu(tree, board, hs, v, oc);
  std::string why;
  OmahaSolverOptions og = oc;
  og.num_threads = 16;
  og.offload_boards = 16;
  og.terminals = cuda::omaha_terminal_factory({}, &why);
  CHECK(bool(og.terminals));
  OmahaSolver gpu(tree, board, hs, v, og);
  CHECK(gpu.offload() != nullptr && std::string(gpu.offload()->name()) == "cuda");
  CHECK_EQ(gpu.num_threads(), 16);
  double worst = 0;
  for (int it = every; it <= iters; it += every) {
    cpu.iterate(every);
    gpu.iterate(every);
    const double ec = cpu.exploitability_pct(), eg = gpu.exploitability_pct();
    const double rel = std::fabs(eg - ec) / std::max(ec, 1e-12);
    const bool ok = rel <= 1e-3 || (ec < 0.1 && std::fabs(eg - ec) <= 1e-4);
    worst = std::max(worst, rel);
    std::printf("  %s %d hands, it %d: cpu %.6f%% gpu %.6f%% pot (rel %.2e)\n", board_s, n, it, ec, eg, rel);
    CHECK(ok);
  }
  // E3: the same solve at 1 thread with another kernel shape and batch size, bit for bit.
  cuda::OmahaCudaOptions shape;
  shape.threads = 128;
  shape.blocks = 3;
  shape.split = 2;
  shape.shared_bins = 211;
  OmahaSolverOptions o2;
  o2.num_threads = 1;
  o2.offload_boards = 48;
  o2.terminals = cuda::omaha_terminal_factory(shape);
  OmahaSolver gpu2(tree, board, hs, v, o2);
  gpu2.iterate(iters);
  CHECK(state_bits(gpu2) == state_bits(gpu));
}

}  // namespace

TEST(cuda_omaha_solver_river) {
  solver_case(pl_config(Street::kRiver, 100, 1000, "50%,pot", "pot"), "Th8h4s3c2h", Variant::kPlo4, 2500, 60, 20, 1);
  TreeConfig raked = pl_config(Street::kRiver, 40, 200, "33%,pot", "pot");
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  solver_case(raked, "Kh9h4c2d7h", Variant::kPlo4, 1200, 40, 20, 2);
  solver_case(pl_config(Street::kRiver, 100, 300, "pot", "pot"), "As7d7c3h2s", Variant::kPlo5, 800, 30, 15, 3);
}

TEST(cuda_omaha_solver_turn) {
  solver_case(pl_config(Street::kTurn, 100, 600, "pot", "pot"), "Jc8d5d2s", Variant::kPlo4, 300, 30, 10, 4);
  TreeConfig shallow = pl_config(Street::kTurn, 100, 130, "50%,pot", "pot");
  shallow.rake_rate = 0.05;
  shallow.rake_cap = 4;
  solver_case(shallow, "Ks7h4c2d", Variant::kPlo4, 250, 20, 10, 5);
}
