// ES-MCCFR trainer: convergence on Kuhn / Leduc (exact NashConv), Hogwild and deterministic modes, discounting,
// average strategy, checkpoints (mccfr.md §3-5; preflop_scope.md §6 V2's determinism checks).
#include <cmath>
#include <cstdio>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/test_games.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "test_framework.hpp"

using namespace gs::mccfr;

namespace {

std::unique_ptr<gs::ThreadPool> pool_of(int threads) {
  gs::ThreadPoolOptions o;
  o.num_threads = threads;
  o.spin_ns = 0;
  return std::make_unique<gs::ThreadPool>(o);
}

template <class G>
ExactResult exact_average(const Trainer<G>& tr) {
  return evaluate_exact(tr.game(), [&](uint32_t node, uint32_t cls, double* out) { tr.average_strategy(node, cls, out); });
}

TrainerOptions small_opts(Mode mode, uint64_t T) {
  TrainerOptions o;
  o.mode = mode;
  o.seed = 42;
  o.iterations_per_round = T;
  o.epoch_iterations = T;
  o.pass_every = 1;
  o.batch = uint32_t(std::min<uint64_t>(T, 64));
  return o;
}

int hw_threads() { return std::max(2, std::min(8, int(std::thread::hardware_concurrency()))); }

}  // namespace

TEST(mccfr_kuhn2_converges_swa_and_pass) {
  KuhnGame g(2);
  auto pool = pool_of(1);
  for (AveragePolicy avg : {AveragePolicy::kAllSwa, AveragePolicy::kAllPass}) {
    TrainerOptions o = small_opts(Mode::kHogwild, 1000);
    o.average = avg;
    Trainer<KuhnGame> tr(g, o, *pool);
    tr.run_rounds(10);
    const double early = exact_average(tr).nash_conv;
    tr.run_rounds(290);  // 3e5 iterations
    const ExactResult r = exact_average(tr);
    std::cout << "    kuhn2 " << (avg == AveragePolicy::kAllSwa ? "swa " : "pass") << " NashConv 1e4 it "
              << early << ", 3e5 it " << r.nash_conv << ", value " << r.value[0] << "\n";
    CHECK(r.nash_conv < 0.01);
    CHECK(r.nash_conv < early);
    CHECK_NEAR(r.value[0], -1.0 / 18.0, 0.01);
    const auto apr = tr.avg_pos_regret();
    CHECK(apr[0] >= 0 && apr[1] >= 0 && apr[0] < 0.05 && apr[1] < 0.05);
  }
}

TEST(mccfr_kuhn3_converges) {
  KuhnGame g(3);
  auto pool = pool_of(1);
  TrainerOptions o = small_opts(Mode::kHogwild, 1000);
  o.average = AveragePolicy::kAllSwa;
  Trainer<KuhnGame> tr(g, o, *pool);
  const double uniform =
      evaluate_exact(g, [](uint32_t, uint32_t, double* out) { out[0] = out[1] = 0.5; }).nash_conv;
  tr.run_rounds(300);
  const ExactResult r = exact_average(tr);
  std::cout << "    kuhn3 NashConv uniform " << uniform << ", 3e5 it " << r.nash_conv << ", values " << r.value[0]
            << " " << r.value[1] << " " << r.value[2] << "\n";
  CHECK_NEAR(r.value[0] + r.value[1] + r.value[2], 0.0, 1e-12);
  // No Nash guarantee for 3 players (preflop_scope.md §6); 3-player Kuhn converges in practice.
  CHECK(r.nash_conv < 0.02);
}

TEST(mccfr_leduc_converges) {
  LeducGame g;
  auto pool = pool_of(1);
  TrainerOptions o = small_opts(Mode::kHogwild, 2000);
  o.average = AveragePolicy::kAllSwa;
  Trainer<LeducGame> tr(g, o, *pool);
  tr.run_rounds(250);  // 5e5 iterations
  const ExactResult r = exact_average(tr);
  std::cout << "    leduc NashConv 5e5 it " << r.nash_conv << ", value " << r.value[0] << "\n";
  CHECK(r.nash_conv < 0.1);
  CHECK_NEAR(r.value[0], -0.0856, 0.03);
}

TEST(mccfr_discount_weight) {
  KuhnGame g(2);
  auto pool = pool_of(1);
  TrainerOptions o = small_opts(Mode::kHogwild, 100);
  Trainer<KuhnGame> tr(g, o, *pool);
  tr.run_rounds(7);
  // Linear weights by epochs of one round: W = T K / 2 after K rounds.
  CHECK_NEAR(tr.weight(), 100 * 7 / 2.0, 1e-9);
  CHECK_EQ(tr.epoch(), uint64_t(7));
  CHECK_EQ(tr.iteration(), uint64_t(700));
  o.epoch_iterations = 0;
  Trainer<KuhnGame> vanilla(g, o, *pool);
  vanilla.run_rounds(7);
  CHECK_EQ(vanilla.weight(), 700.0);
  o.epoch_iterations = 200;
  o.discount_until = 400;
  Trainer<KuhnGame> early(g, o, *pool);
  early.run_rounds(7);  // discounts at 200 (x 1/2) and 400 (x 2/3), then plain sums
  CHECK_NEAR(early.weight(), ((200 * 0.5) + 200) * (2.0 / 3.0) + 300, 1e-9);
  CHECK_EQ(early.epoch(), uint64_t(2));
}

TEST(mccfr_deterministic_thread_independent) {
  LeducGame g;
  for (AveragePolicy avg : {AveragePolicy::kAllSwa, AveragePolicy::kAllPass}) {
    TrainerOptions o = small_opts(Mode::kDeterministic, 4096);
    o.batch = 256;
    o.average = avg;
    uint64_t ref = 0;
    for (int threads : {1, 2, 3, hw_threads()}) {
      auto pool = pool_of(threads);
      Trainer<LeducGame> tr(g, o, *pool);
      tr.run_rounds(6);
      const uint64_t h = tr.store().hash();
      if (threads == 1) ref = h;
      CHECK_EQ(h, ref);
      CHECK_EQ(tr.stats().traversals, uint64_t(6 * 4096 * 2));
    }
    // A different batch is a different (staler or fresher) algorithm.
    o.batch = 128;
    auto pool = pool_of(2);
    Trainer<LeducGame> tr(g, o, *pool);
    tr.run_rounds(6);
    CHECK(tr.store().hash() != ref);
  }
}

TEST(mccfr_hogwild_one_thread_reproducible_and_parallel_converges) {
  LeducGame g;
  TrainerOptions o = small_opts(Mode::kHogwild, 4096);
  auto p1 = pool_of(1);
  Trainer<LeducGame> a(g, o, *p1), b(g, o, *p1);
  a.run_rounds(4);
  b.run_rounds(4);
  CHECK_EQ(a.store().hash(), b.store().hash());
  // Hogwild at several threads against one thread, a few seeds each (4e5 iterations). Not the same
  // distribution on a table this small: lost updates on the 288 shared infosets cost some convergence (16
  // threads on the box: mean NashConv 0.042 against 0.034, mc4.md §8), so the bound is a ratio of means.
  auto pn = pool_of(hw_threads());
  double one = 0, many = 0;
  const int seeds = 4;
  for (int s = 0; s < seeds; ++s) {
    o.seed = 100 + uint64_t(s);
    Trainer<LeducGame> c1(g, o, *p1), cn(g, o, *pn);
    c1.run_rounds(100);
    cn.run_rounds(100);
    one += exact_average(c1).nash_conv / seeds;
    many += exact_average(cn).nash_conv / seeds;
  }
  std::cout << "    leduc hogwild 4e5 it, mean NashConv over " << seeds << " seeds: 1 thread " << one << ", "
            << pn->num_threads() << " threads " << many << " (ratio " << many / one << ")\n";
  CHECK(one < 0.1);
  CHECK(many < 1.5 * one);
}

TEST(mccfr_set_pool_between_rounds) {
  // Deterministic mode: changing the pool between rounds (mccfr.md §8) leaves the run bitwise unchanged.
  LeducGame g;
  TrainerOptions o = small_opts(Mode::kDeterministic, 1024);
  o.batch = 128;
  auto p1 = pool_of(1), p2 = pool_of(2), p3 = pool_of(3);
  Trainer<LeducGame> straight(g, o, *p2);
  straight.run_rounds(6);
  Trainer<LeducGame> moved(g, o, *p3);
  moved.run_rounds(2);
  moved.set_pool(*p1);
  CHECK(&moved.pool() == p1.get());
  moved.run_rounds(2);
  moved.set_pool(*p2);
  moved.run_rounds(2);
  CHECK_EQ(moved.store().hash(), straight.store().hash());
  // Hogwild: at one thread, a move between one-thread pools changes nothing either.
  o.mode = Mode::kHogwild;
  auto q1 = pool_of(1);
  Trainer<LeducGame> h(g, o, *p1), hm(g, o, *p1);
  h.run_rounds(4);
  hm.run_rounds(2);
  hm.set_pool(*q1);
  hm.run_rounds(2);
  CHECK_EQ(hm.store().hash(), h.store().hash());
}

TEST(mccfr_checkpoint_resume_bitwise) {
  LeducGame g;
  for (Mode mode : {Mode::kDeterministic, Mode::kHogwild}) {
    TrainerOptions o = small_opts(mode, 1024);
    o.batch = 128;
    o.epoch_iterations = 2048;
    o.pass_every = 3072;
    o.average = AveragePolicy::kAllPass;
    // Deterministic mode at any thread count; Hogwild only at one thread.
    auto pa = pool_of(mode == Mode::kDeterministic ? 3 : 1);
    auto pb = pool_of(mode == Mode::kDeterministic ? 2 : 1);
    Trainer<LeducGame> whole(g, o, *pa);
    whole.run_rounds(10);
    Trainer<LeducGame> first(g, o, *pb);
    first.run_rounds(5);
    const size_t n = first.store().layout().infoset_actions;
    std::vector<float> r(n);
    std::vector<double> s(n);
    first.store().export_regrets(r);
    first.store().export_averages(s);
    const TrainerState st = first.state();
    Trainer<LeducGame> resumed(g, o, *pa);
    resumed.restore(st, r, s);
    CHECK_EQ(resumed.weight(), first.weight());
    CHECK_EQ(resumed.epoch(), first.epoch());
    resumed.run_rounds(5);
    CHECK_EQ(resumed.iteration(), whole.iteration());
    CHECK_EQ(resumed.weight(), whole.weight());
    CHECK_EQ(resumed.store().hash(), whole.store().hash());
    // A checkpoint with other options is refused.
    TrainerState other = st;
    other.options.seed = 43;
    bool threw = false;
    try {
      resumed.restore(other, r, s);
    } catch (const std::invalid_argument& e) {
      threw = std::string(e.what()).find("seed") != std::string::npos;
    }
    CHECK(threw);
  }
}

TEST(mccfr_pass_prefix_rule) {
  // Kuhn with a pass node below an SWA node is refused under the per-node policy.
  struct Mixed : KuhnGame {
    Mixed() : KuhnGame(2) {
      tree_mut().nodes[1].average = AverageKind::kPass;  // node 1 ("c") under the SWA root
    }
    PublicTree& tree_mut() { return const_cast<PublicTree&>(tree()); }
  };
  Mixed g;
  auto pool = pool_of(1);
  TrainerOptions o = small_opts(Mode::kHogwild, 10);
  bool threw = false;
  try {
    Trainer<Mixed> tr(g, o, *pool);
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).find("prefix") != std::string::npos;
  }
  CHECK(threw);
  o.average = AveragePolicy::kAllSwa;
  Trainer<Mixed> ok(g, o, *pool);  // overriding the per-node choice is fine
  ok.run_rounds(1);
}

namespace {
// One player, one decision: action 0 pays 1, action 1 pays 0.
struct Solo {
  struct Deal {};
  PublicTree t;
  Solo() {
    const uint32_t r = t.add(PublicNode{NodeKind::kDecision, AverageKind::kSwa, 0, 0, 2, 0, 1, 0, 0});
    t.set_child(r, 0, t.add(PublicNode{}));
    t.set_child(r, 1, t.add(PublicNode{}));
  }
  int num_players() const { return 1; }
  const PublicTree& tree() const { return t; }
  void deal(RngStream&, Deal&) const {}
  uint32_t infoset_class(uint32_t, Deal&) const { return 0; }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  double utility(uint32_t node, int, Deal&) const { return node == 1 ? 1.0 : 0.0; }
};
}  // namespace

TEST(mccfr_swa_reach_checks) {
  auto pool = pool_of(1);
  TrainerOptions o = small_opts(Mode::kHogwild, 10);
  // An SWA node where the actor is the only player in is never averaged: refused; the pass averages it.
  Solo solo;
  bool threw = false;
  try {
    Trainer<Solo> tr(solo, o, *pool);
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).find("never averaged") != std::string::npos;
  }
  CHECK(threw);
  o.average = AveragePolicy::kAllPass;
  Trainer<Solo> tr(solo, o, *pool);
  tr.run_rounds(10);
  double avg[2];
  tr.average_strategy(0, 0, avg);
  CHECK(avg[0] > 0.9);
  // SWA nodes whose weight includes a third player's reach: none in two-player games; in 3-player Kuhn all 12
  // decision nodes but the root (where nobody has acted yet); none when every node uses the pass.
  o.average = AveragePolicy::kAllSwa;
  KuhnGame k2(2), k3(3);
  LeducGame leduc;
  CHECK_EQ(Trainer<KuhnGame>(k2, o, *pool).swa_multiparty_nodes(), uint64_t(0));
  CHECK_EQ(Trainer<LeducGame>(leduc, o, *pool).swa_multiparty_nodes(), uint64_t(0));
  const uint64_t m3 = Trainer<KuhnGame>(k3, o, *pool).swa_multiparty_nodes();
  std::cout << "    kuhn3: " << m3 << " of " << k3.tree().size() << " nodes are multiparty SWA nodes\n";
  CHECK_EQ(m3, uint64_t(11));
  o.average = AveragePolicy::kAllPass;
  CHECK_EQ(Trainer<KuhnGame>(k3, o, *pool).swa_multiparty_nodes(), uint64_t(0));
}

TEST(mccfr_deterministic_fixture_hashes) {
  // Deterministic-mode table hashes (preflop_scope.md §6 fixtures): the same on every thread count and, with
  // floating-point contraction off in the trainer, on every platform.
  KuhnGame k3(3);
  LeducGame leduc;
  TrainerOptions o = small_opts(Mode::kDeterministic, 2048);
  o.batch = 256;
  o.pass_every = 3;
  auto pool = pool_of(hw_threads());
  Trainer<KuhnGame> a(k3, o, *pool);
  a.run_rounds(5);
  o.average = AveragePolicy::kAllPass;
  Trainer<LeducGame> b(leduc, o, *pool);
  b.run_rounds(5);
  std::printf("    deterministic hashes: kuhn3 %016llx leduc %016llx\n", (unsigned long long)a.store().hash(),
              (unsigned long long)b.store().hash());
  // Pinned on macOS arm64 (Apple Clang 21) and Linux x86-64 (Clang 18), 2026-12-07.
  CHECK_EQ(a.store().hash(), 0x301abf3779d15bfbull);
  CHECK_EQ(b.store().hash(), 0xc9a79b38ccbc836dull);
}

// ---- Node locking (MC18; trainer.hpp header comment)

namespace {

// Kuhn, two players: player 0's infosets locked to a strategy that is not an equilibrium (bets the queen half the
// time, never bluffs the jack, calls a bet with the queen always).
std::vector<InfosetLock> kuhn_p0_locks(const KuhnGame& g) {
  std::vector<InfosetLock> out;
  const PublicTree& t = g.tree();
  for (uint32_t i = 0; i < t.size(); ++i) {
    const PublicNode& n = t.node(i);
    if (n.kind != NodeKind::kDecision || n.actor != 0) continue;
    const bool root = i == 0;  // check (0) or bet (1); facing a bet: fold (0) or call (1)
    for (uint32_t c = 0; c < n.num_classes; ++c) {
      const double second = root ? (c == 0 ? 0.0 : c == 1 ? 0.5 : 1.0) : (c == 0 ? 0.0 : 1.0);
      out.push_back({i, c, {1.0 - second, second}});
    }
  }
  return out;
}

}  // namespace

// Player 0 locked everywhere: its averages are the lock, its tables are never touched, and player 1 learns an
// exact best response to it (the exact evaluator's best response of player 1 against the locked profile).
TEST(mccfr_locks_kuhn_best_response) {
  KuhnGame g(2);
  auto pool = pool_of(1);
  for (AveragePolicy avg : {AveragePolicy::kAllSwa, AveragePolicy::kAllPass}) {
    TrainerOptions o = small_opts(Mode::kHogwild, 1000);
    o.average = avg;
    Trainer<KuhnGame> tr(g, o, *pool);
    const auto locks = kuhn_p0_locks(g);
    tr.set_locks(locks);
    CHECK_EQ(tr.locked_infosets(), uint64_t(locks.size()));
    tr.run_rounds(200);
    const ExactResult r = exact_average(tr);
    const double gain1 = r.best_response[1] - r.value[1];
    std::cout << "    kuhn2 locked p0 (" << (avg == AveragePolicy::kAllSwa ? "swa" : "pass") << "): p1 value "
              << r.value[1] << ", best response " << r.best_response[1] << ", gain " << gain1 << "\n";
    CHECK(gain1 >= -1e-12 && gain1 < 2e-3);
    CHECK(r.best_response[0] - r.value[0] > 0.01);  // the lock itself is exploitable: it is not an equilibrium
    for (const InfosetLock& l : locks) {
      double s[2], cur[2];
      tr.average_strategy(l.node, l.cls, s);
      tr.current_strategy(l.node, l.cls, cur);
      CHECK(s[0] == l.strategy[0] && s[1] == l.strategy[1]);
      CHECK(cur[0] == l.strategy[0] && cur[1] == l.strategy[1]);
      const float* rg = tr.store().regrets(l.node, l.cls);
      const double* av = tr.store().averages(l.node, l.cls);
      CHECK(rg[0] == 0 && rg[1] == 0 && av[0] == 0 && av[1] == 0);  // never updated
    }
    // avg_pos_regret counts the unlocked player only.
    const auto apr = tr.avg_pos_regret();
    CHECK_EQ(apr[0], 0.0);
    CHECK(apr[1] > 0);
  }
}

// Locks in deterministic mode: the same tables at any thread count; locking and clearing before the first round
// is the unlocked run bit for bit; a refused lock set changes nothing.
TEST(mccfr_locks_deterministic_and_cleared) {
  LeducGame g;
  TrainerOptions o = small_opts(Mode::kDeterministic, 2048);
  o.batch = 128;
  o.average = AveragePolicy::kAllPass;
  std::vector<InfosetLock> locks;
  const PublicNode& root = g.tree().node(0);
  for (uint32_t c = 0; c < root.num_classes; ++c) {
    std::vector<double> row(root.num_children, 0.0);
    row[c % root.num_children] = 3.0;  // normalized by the trainer
    row[root.num_children - 1] += 1.0;
    locks.push_back({0, c, row});
  }
  uint64_t ref = 0;
  for (int threads : {1, 3}) {
    auto pool = pool_of(threads);
    Trainer<LeducGame> tr(g, o, *pool);
    tr.set_locks(locks);
    tr.run_rounds(4);
    if (threads == 1) ref = tr.store().hash();
    CHECK_EQ(tr.store().hash(), ref);
    double s[kMaxActions];
    tr.average_strategy(0, 1, s);
    double sum = 0;
    for (uint32_t a = 0; a < root.num_children; ++a) sum += s[a];
    CHECK_NEAR(sum, 1.0, 1e-15);
  }
  auto pool = pool_of(2);
  Trainer<LeducGame> plain(g, o, *pool), cleared(g, o, *pool);
  cleared.set_locks(locks);
  cleared.set_locks({});
  CHECK_EQ(cleared.locked_infosets(), uint64_t(0));
  plain.run_rounds(4);
  cleared.run_rounds(4);
  CHECK_EQ(plain.store().hash(), cleared.store().hash());
  CHECK(plain.store().hash() != ref);

  // Refusals: nothing changes.
  Trainer<LeducGame> tr(g, o, *pool);
  tr.set_locks(locks);
  const auto refused = [&](InfosetLock bad) {
    std::vector<InfosetLock> v = locks;
    v.push_back(std::move(bad));
    bool threw = false;
    try {
      tr.set_locks(v);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    CHECK_EQ(tr.locked_infosets(), uint64_t(locks.size()));
  };
  uint32_t terminal = 0;
  while (g.tree().node(terminal).kind != NodeKind::kTerminal) ++terminal;
  refused({terminal, 0, {1.0}});
  refused({0, root.num_classes, std::vector<double>(root.num_children, 1.0)});
  refused({0, 0, std::vector<double>(root.num_children + 1, 1.0)});
  refused({0, 0, std::vector<double>(root.num_children, 0.0)});
  std::vector<double> neg(root.num_children, 1.0);
  neg[0] = -1;
  refused({0, 0, neg});
  std::vector<double> nan(root.num_children, 1.0);
  nan[0] = std::nan("");
  refused({0, 0, nan});
}
