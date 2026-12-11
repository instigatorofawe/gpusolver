// PL4g (docs/design/pl4g.md): the terminal-offload seam of the exact K-card engine. With the CPU reference backend
// the batched river pass must be bitwise the engine without a backend (gate E1) on river and turn roots, any
// thread count and any batch size; flop roots and browse-only solvers never build a backend.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

CardMask board_mask_of(const std::vector<Card>& b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

HandSet random_set(int k, CardMask dead, int n, std::mt19937_64& rng) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(all.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(all.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(k, all, w);
}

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

// Regrets, cumulative strategies, best-response and current values, root EVs: every bit.
std::vector<uint32_t> state_bits(OmahaSolver& s) {
  std::vector<uint32_t> f;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) f.push_back(std::bit_cast<uint32_t>(row[i]));
  }
  auto push = [&](double x) {
    f.push_back(uint32_t(std::bit_cast<uint64_t>(x)));
    f.push_back(uint32_t(std::bit_cast<uint64_t>(x) >> 32));
  };
  for (double x : s.best_response_values()) push(x);
  for (double x : s.current_values()) push(x);
  const OmahaRootValues rv = s.root_values();
  for (int p = 0; p < 2; ++p)
    for (float x : rv.ev[size_t(p)]) f.push_back(std::bit_cast<uint32_t>(x));
  return f;
}

// E1 for one spot: the solver without a backend (1 thread) against the CPU backend at 1, 3 and 16 threads (16: more
// pool workers than the small spots' phase-1 / phase-3 tiles) and several batch sizes (and a thread-count switch
// between iterations).
void check_cpu_backend(const TreeConfig& cfg, const char* board_text, Variant v, std::array<int, 2> n, uint64_t seed,
                       int iters, std::vector<int> batches) {
  const ActionTree tree(cfg);
  const auto board = cards_of(board_text);
  std::mt19937_64 rng(seed);
  const int k = hole_cards(v);
  const std::array<HandSet, 2> hs = {random_set(k, board_mask_of(board), n[0], rng), random_set(k, board_mask_of(board), n[1], rng)};
  OmahaSolverOptions o0;
  o0.num_threads = 1;
  OmahaSolver ref(tree, board, hs, v, o0);
  CHECK(ref.offload() == nullptr);
  ref.iterate(iters);
  const std::vector<uint32_t> want = state_bits(ref);
  int calls = 0;
  for (int threads : {1, 3, 16}) {
    for (int batch : batches) {
      OmahaSolverOptions o;
      o.num_threads = threads;
      o.offload_boards = batch;
      o.terminals = [&](const OmahaTerminalSetup& s) {
        ++calls;
        return make_cpu_omaha_terminals(s);
      };
      OmahaSolver s(tree, board, hs, v, o);
      CHECK(s.offload() != nullptr);
      // The batched pass's rows exist from construction on (the CPU backend's terminal scratch comes on top while
      // it runs; plo_offload_memory_estimate checks that the rows never grow).
      const size_t rows = s.memory().offload;
      CHECK(rows > 0);
      s.iterate(iters);
      CHECK(s.memory().offload >= rows);
      const bool same = state_bits(s) == want;
      if (!same) std::printf("  cpu backend differs: %s, %d threads, batch %d\n", board_text, threads, batch);
      CHECK(same);
    }
  }
  CHECK_EQ(calls, int(3 * batches.size()));
  // Thread switches between iterations (the backend rebinds to the new pool).
  OmahaSolverOptions o;
  o.num_threads = 1;
  o.offload_boards = batches.back();
  o.terminals = make_cpu_omaha_terminals;
  OmahaSolver sw(tree, board, hs, v, o);
  sw.iterate(iters / 2);
  sw.set_num_threads(4);
  sw.iterate(iters - iters / 2);
  CHECK(state_bits(sw) == want);
}

}  // namespace

TEST(plo_offload_cpu_backend_river_bitwise) {
  check_cpu_backend(pl_config(Street::kRiver, 100, 1000, "50%,pot", "pot"), "Th8h4s3c2h", Variant::kPlo4,
                    {3000, 2600}, 7, 10, {1});
  TreeConfig raked = pl_config(Street::kRiver, 40, 200, "33%,pot", "pot");
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  check_cpu_backend(raked, "Kh9h4c2d7h", Variant::kPlo4, {1500, 1300}, 11, 8, {1});
  check_cpu_backend(pl_config(Street::kRiver, 100, 300, "pot", "pot"), "As7d7c3h2s", Variant::kPlo5, {900, 800}, 13,
                    6, {1});
  check_cpu_backend(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"), "Qs9d6c3h2h", Variant::kNlhe,
                    {500, 450}, 17, 12, {1});
}

TEST(plo_offload_cpu_backend_turn_bitwise) {
  // Deep stacks (river decisions under every chance node) and short stacks (all-in on the turn: chance nodes
  // whose child is a showdown), unraked and raked; batches of 1, 5 and all 48 boards.
  check_cpu_backend(pl_config(Street::kTurn, 100, 600, "pot", "pot"), "Jc8d5d2s", Variant::kPlo4, {260, 230}, 3, 6,
                    {1, 5, 48});
  TreeConfig shallow = pl_config(Street::kTurn, 100, 130, "50%,pot", "pot");
  shallow.rake_rate = 0.05;
  shallow.rake_cap = 4;
  check_cpu_backend(shallow, "Ks7h4c2d", Variant::kPlo4, {200, 240}, 5, 6, {7, 48});
  check_cpu_backend(pl_config(Street::kTurn, 60, 300, "pot", ""), "Qd8s5s2h", Variant::kNlhe, {180, 170}, 9, 8,
                    {16});
}

namespace {

// The CPU backend with its row blocks counted as exactly what it was asked for (host_bytes = the row blocks), so
// memory() can be compared with estimate_offload_memory, which leaves out a backend's own scratch.
class RowsOnly final : public OmahaTerminalBackend {
 public:
  explicit RowsOnly(const OmahaTerminalSetup& s) : inner_(make_cpu_omaha_terminals(s)) {}
  const char* name() const override { return "rows"; }
  float* host_rows(int which, size_t floats) override {
    auto& v = rows_[size_t(which & 1)];
    if (v.size() < floats) v.resize(floats);
    return v.data();
  }
  void evaluate(int trav, const float* reach, size_t rf, float* out, size_t of,
                std::span<const OmahaTerminalTask> tasks) override {
    inner_->evaluate(trav, reach, rf, out, of, tasks);
  }
  void set_pool(ThreadPool* p) override { inner_->set_pool(p); }
  size_t host_bytes() const override { return (rows_[0].size() + rows_[1].size()) * sizeof(float); }
  size_t device_bytes() const override { return 0; }

 private:
  std::unique_ptr<OmahaTerminalBackend> inner_;
  std::array<std::vector<float>, 2> rows_;
};

bool same_parts(const OmahaMemory& a, const OmahaMemory& b) {
  return a.strategies == b.strategies && a.workspace == b.workspace && a.river_pass == b.river_pass &&
         a.scratch == b.scratch && a.subsets == b.subsets && a.ranks == b.ranks && a.offload == b.offload;
}

void check_offload_memory(const TreeConfig& cfg, const char* board_text, std::array<int, 2> n, int batch,
                          uint64_t seed) {
  const ActionTree tree(cfg);
  const auto board = cards_of(board_text);
  std::mt19937_64 rng(seed);
  const std::array<HandSet, 2> hs = {random_set(4, board_mask_of(board), n[0], rng),
                                     random_set(4, board_mask_of(board), n[1], rng)};
  const uint32_t bins = SubsetIndex::count_bins(hs[0], hs[1]);
  const bool river = cfg.initial_street == Street::kRiver;
  OmahaSolverOptions o;
  o.num_threads = 1;
  o.offload_boards = batch;
  o.terminals = [](const OmahaTerminalSetup& s) { return std::make_unique<RowsOnly>(s); };
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
  CHECK(s.offload() != nullptr);
  for (int t : {1, 3, 16, 2}) {
    s.set_num_threads(t);
    const OmahaMemory est = OmahaSolver::estimate_offload_memory(tree, n, 4, t, bins, batch);
    // The unbatched engine's estimate: PL4k's batching steps aside with a backend (pl4k.md §2.6).
    const OmahaMemory plain = OmahaSolver::estimate_memory(tree, n, 4, t, bins, false);
    const OmahaMemory got = s.memory();
    if (!same_parts(got, est))
      std::printf("  %s, %d threads: memory %zu (workspace %zu, offload %zu), estimate %zu (%zu, %zu)\n", board_text,
                  t, got.total(), got.workspace, got.offload, est.total(), est.workspace, est.offload);
    CHECK(same_parts(got, est));
    CHECK(same_parts(s.memory_at_threads(t), est));
    // No river-pass rows and no parallel chance slots; the offload rows are the only addition.
    CHECK_EQ(got.river_pass, size_t(0));
    const size_t row = size_t((std::max(n[0], n[1]) + 15) / 16 * 16);
    const size_t slots = !river && t > 1 ? size_t(kNumCards - 4) * row * 4 : 0;
    CHECK_EQ(est.workspace + slots, plain.workspace);
    CHECK(est.offload > 0);
    s.iterate(2);
    CHECK(same_parts(s.memory(), est));  // the pass never grows its rows
  }
  // Flop roots ignore the backend: the plain estimate.
  const ActionTree flop(pl_config(Street::kFlop, 60, 120, "pot", ""));
  CHECK(same_parts(OmahaSolver::estimate_offload_memory(flop, n, 4, 3, bins, batch),
                   OmahaSolver::estimate_memory(flop, n, 4, 3, bins)));
}

}  // namespace

TEST(plo_offload_memory_estimate) {
  check_offload_memory(pl_config(Street::kRiver, 100, 1000, "50%,pot", "pot"), "Th8h4s3c2h", {700, 650}, 16, 31);
  check_offload_memory(pl_config(Street::kTurn, 100, 600, "pot", "pot"), "Jc8d5d2s", {160, 150}, 5, 33);
  check_offload_memory(pl_config(Street::kTurn, 100, 130, "50%,pot", "pot"), "Ks7h4c2d", {120, 140}, 100, 35);
}

TEST(plo_offload_contracts) {
  int calls = 0;
  auto counting = [&](const OmahaTerminalSetup& s) {
    ++calls;
    CHECK(s.hands[0] && s.hands[1] && s.subsets && s.pool);
    return make_cpu_omaha_terminals(s);
  };
  std::mt19937_64 rng(21);
  // Flop root: the factory is not called; the solver is the CPU engine.
  {
    const ActionTree tree(pl_config(Street::kFlop, 60, 120, "pot", ""));
    const auto board = cards_of("Qs9d6c");
    const std::array<HandSet, 2> hs = {random_set(4, board_mask_of(board), 8, rng), random_set(4, board_mask_of(board), 8, rng)};
    OmahaSolverOptions o;
    o.num_threads = 2;
    o.terminals = counting;
    OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    CHECK(s.offload() == nullptr);
    CHECK_EQ(s.memory().offload, size_t(0));
  }
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "pot", "pot"));
  const auto board = cards_of("Kh9h4c2d7h");
  const std::array<HandSet, 2> hs = {random_set(4, board_mask_of(board), 300, rng), random_set(4, board_mask_of(board), 300, rng)};
  // Browse-only: never.
  {
    OmahaSolverOptions o;
    o.browse_only = true;
    o.terminals = counting;
    OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    CHECK(s.offload() == nullptr);
  }
  CHECK_EQ(calls, 0);
  // A factory that returns null (no device): the CPU engine.
  {
    OmahaSolverOptions o;
    o.terminals = [](const OmahaTerminalSetup&) { return std::unique_ptr<OmahaTerminalBackend>(); };
    OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    CHECK(s.offload() == nullptr);
    s.iterate(2);
  }
  // River root with a backend: the river pass rows are not allocated at any thread count.
  {
    OmahaSolverOptions o;
    o.num_threads = 4;
    o.terminals = counting;
    OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    CHECK_EQ(calls, 1);
    CHECK(s.offload() != nullptr);
    CHECK_EQ(s.memory().river_pass, size_t(0));
    s.set_num_threads(8);
    CHECK_EQ(s.memory().river_pass, size_t(0));
    s.iterate(2);
    CHECK(std::string(s.offload()->name()) == "cpu");
  }
}
