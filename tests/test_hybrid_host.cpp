// hybrid orchestration (P3, docs/design/multiplatform.md §5.4): HybridSolver<Device> over the test-only
// HostDevice (src/hybrid/host_device.hpp), on every platform. HostDevice runs the river training program with
// CpuSolver's arithmetic, so a full offload is bitwise CpuSolver; the resident-shard model (CUDA's plan)
// must give the same bits as the zero-copy one (Metal's), and its NaN-poisoned copies catch a missing
// shard range, reach range or host sync.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "core/cpu_engine.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "hybrid/device_memory.hpp"
#include "hybrid/host_device.hpp"
#include "hybrid_suite.hpp"
#include "lock_test_util.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;
using hybrid::HostDevice;
using hybrid::ResidentHostDevice;
template <class D>
using HostHybrid = hybrid::HybridSolver<D>;

namespace {

HybridSolverOptions host_opts(bool iso, double fraction, int threads = 4, int parts = 0) {
  HybridSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  o.gpu_fraction = fraction;
  o.gpu_parts = parts;
  return o;
}

TreeConfig hh_turn_config(double rake_rate = 0) {  // river raises: several showdowns per river subtree
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  c.rake_rate = rake_rate;
  c.rake_cap = rake_rate > 0 ? 3 : 0;
  return c;
}
constexpr const char* kHhOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kHhIp = "QQ-99,AQ,KJs,76s,A5s,JTs";

bool same_arrays(const Solver& s, const Arena& a, const Arena& b) {
  const TreeLayout& L = s.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    if (std::memcmp(a.at<std::byte>(L.region_offset(k)), b.at<std::byte>(L.region_offset(k)), L.region_bytes(k)))
      return false;
  return true;
}

bool same_bits(double a, double b) { return std::memcmp(&a, &b, sizeof a) == 0; }

struct Spot {
  const char* name;
  TreeConfig cfg;
  const char* board;
  const char* oop;
  const char* ip;
};
std::vector<Spot> spots() {
  return {{"turn", hh_turn_config(), "Ks7s2s5h", kHhOop, kHhIp},
          {"turn raked", hh_turn_config(0.05), "QsJh2h8d", kHhOop, kHhIp},
          {"flop", brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp}};
}

}  // namespace

TEST(hybrid_host_full_offload_is_cpu_bitwise) {
  // gpu_fraction 1: every river board on the device, summed in board order into one partial slot, exactly
  // as CpuSolver with one river segment sums them; the device's node and terminal arithmetic is the CPU's.
  // So iterates, evaluation and strategies are bitwise CpuSolver's, for both memory models, with strategy reads
  // between the rounds too.
  for (const Spot& sp : spots()) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const bool iso : {false, true}) {
      CpuSolverOptions co;
      co.use_isomorphism = iso;
      co.num_threads = 4;
      co.river_segments = 1;
      CpuSolver cpu(tree, board, hands, co);
      HostHybrid<HostDevice> a(tree, board, hands, host_opts(iso, 1.0, 3, 2));
      HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(iso, 1.0, 5, 3));
      CHECK(a.gpu_enabled() && b.gpu_enabled());
      CHECK(a.gpu_fraction() == 1.0);
      bool same = true;
      const std::vector<NodeRef> inst = cpu.decision_instances();
      for (int round = 0; round < 3; ++round) {
        cpu.iterate(4);
        a.iterate(4);
        b.iterate(4);
        // Live strategy reads between rounds (rows synced one by one on the resident model): the CPU's answers.
        for (size_t i = size_t(round); i < inst.size(); i += 7)
          same = same && hybrid_suite::read_strategies(b, inst[i]) == hybrid_suite::read_strategies(cpu, inst[i]);
        const double e = cpu.exploitability();
        same = same && same_bits(e, a.exploitability()) && same_bits(e, b.exploitability());
      }
      same = same && same_arrays(cpu, cpu.arena(), a.arena()) && same_arrays(cpu, cpu.arena(), b.arena());
      const RootValues rc = cpu.root_values(), rb = b.root_values();
      for (int p = 0; p < 2; ++p) same = same && rc.ev[p] == rb.ev[p];
      std::printf("    %s iso=%d: expl %.6f; hybrid(host, resident) == cpu bitwise: %d\n", sp.name, int(iso),
                  cpu.exploitability(), int(same));
      CHECK(same);
    }
  }
}

TEST(hybrid_host_locked_full_offload_is_cpu_bitwise) {
  // E10: with every river board on the device, a locked solve is bitwise CpuSolver's locked solve (one river
  // segment), for both memory models: the zero-copy device sees the engine's fix-up in the arena, the resident one
  // rewrites its copies (apply_locked_rows). Best responses respect the locks on the CPU path.
  for (const Spot& sp : spots()) {
    if (sp.cfg.raked()) continue;
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const bool iso : {false, true}) {
      CpuSolverOptions co;
      co.use_isomorphism = iso;
      co.num_threads = 4;
      co.river_segments = 1;
      CpuSolver cpu(tree, board, hands, co);
      HostHybrid<HostDevice> a(tree, board, hands, host_opts(iso, 1.0, 3, 2));
      HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(iso, 1.0, 5, 3));
      const auto locks = hybrid_suite::device_locks(cpu, 9);
      cpu.set_locks(locks);
      a.set_locks(locks);
      b.set_locks(locks);
      const int64_t applies0 = ResidentHostDevice::locked_row_applies.load();
      bool same = true;
      for (int round = 0; round < 3; ++round) {
        cpu.iterate(3);
        a.iterate(3);
        b.iterate(3);
        const double e = cpu.exploitability();
        same = same && same_bits(e, a.exploitability()) && same_bits(e, b.exploitability());
      }
      same = same && same_arrays(cpu, cpu.arena(), a.arena()) && same_arrays(cpu, cpu.arena(), b.arena());
      const int64_t applies = ResidentHostDevice::locked_row_applies.load() - applies0;
      std::printf("    %s iso=%d: %zu locked rows, expl %.6f; hybrid(host, resident) == cpu bitwise: %d; resident "
                  "rewrites %lld\n",
                  sp.name, int(iso), cpu.locked_rows(), cpu.exploitability(), int(same), (long long)applies);
      CHECK(same);
      CHECK_EQ(applies, int64_t(2 * 9));  // once per training traversal
      // Clearing drops the device's copies too: training goes on bitwise.
      cpu.clear_locks();
      b.clear_locks();
      cpu.iterate(2);
      b.iterate(2);
      CHECK(same_arrays(cpu, cpu.arena(), b.arena()));
      CHECK_EQ(ResidentHostDevice::locked_row_applies.load() - applies0, int64_t(2 * 9));
    }
  }
}

TEST(hybrid_host_locked_solve_matches_cpu) {
  hybrid_suite::locked_solve_matches_cpu<HostHybrid<HostDevice>>();
  hybrid_suite::locked_solve_matches_cpu<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_average_start_is_bitwise) {
  hybrid_suite::average_start_is_bitwise<hybrid::HybridSolver<hybrid::HostDevice>>();
  hybrid_suite::average_start_is_bitwise<hybrid::HybridSolver<hybrid::ResidentHostDevice>>();
}

TEST(hybrid_host_pair_average_is_bitwise) {
  hybrid_suite::pair_average_is_bitwise<hybrid::HybridSolver<hybrid::HostDevice>>();
  hybrid_suite::pair_average_is_bitwise<hybrid::HybridSolver<hybrid::ResidentHostDevice>>();
}

TEST(hybrid_host_compact_average_matches_f32) {
  hybrid_suite::compact_average_matches_f32<hybrid::HybridSolver<hybrid::HostDevice>>();
  hybrid_suite::compact_average_matches_f32<hybrid::HybridSolver<hybrid::ResidentHostDevice>>();
}

TEST(hybrid_host_tied_is_cpu_bitwise) {
  // Bucket-tied training (MC11b): zero-copy (the host operations on the device's arena) and resident without
  // the tied hooks (regret half synced back and forth around the host operations).
  hybrid_suite::tied_matches_cpu<HostHybrid<HostDevice>>(true, 0);
  hybrid_suite::tied_matches_cpu<HostHybrid<ResidentHostDevice>>(true, 0);
}

TEST(hybrid_host_unlocked_full_offload_is_cpu_bitwise) {
  // E10b: locked = false writes on device boards sync resident shards and continue bitwise identically to CPU,
  // with zero persistent locked rows and zero resident locked-row rewrites.
  for (const Spot& sp : spots()) {
    if (sp.cfg.raked()) continue;
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const bool iso : {false, true}) {
      CpuSolverOptions co;
      co.use_isomorphism = iso;
      co.num_threads = 4;
      co.river_segments = 1;
      CpuSolver cpu(tree, board, hands, co);
      HostHybrid<HostDevice> a(tree, board, hands, host_opts(iso, 1.0, 3, 2));
      HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(iso, 1.0, 5, 3));
      // Train first so device shards are live before applying unlocked strategy writes.
      cpu.iterate(2);
      a.iterate(2);
      b.iterate(2);
      auto edits = hybrid_suite::device_locks(cpu, 61);
      for (auto& e : edits) e.locked = false;
      cpu.set_locks(edits);
      a.set_locks(edits);
      b.set_locks(edits);
      CHECK_EQ(cpu.locked_rows(), size_t(0));
      CHECK_EQ(a.locked_rows(), size_t(0));
      CHECK_EQ(b.locked_rows(), size_t(0));
      const LockedView v0 = locked_view(b, edits);
      CHECK(same_arrays(cpu, cpu.arena(), a.arena()));
      CHECK(same_arrays(cpu, cpu.arena(), b.arena()));
      const int64_t applies0 = ResidentHostDevice::locked_row_applies.load();
      cpu.iterate(5);
      a.iterate(5);
      b.iterate(5);
      const double ec = cpu.exploitability();
      CHECK(same_bits(ec, a.exploitability()));
      CHECK(same_bits(ec, b.exploitability()));
      CHECK(same_arrays(cpu, cpu.arena(), a.arena()));
      CHECK(same_arrays(cpu, cpu.arena(), b.arena()));
      CHECK_EQ(ResidentHostDevice::locked_row_applies.load() - applies0, int64_t(0));
      CHECK(!same_floats(v0.avg, locked_view(b, edits).avg));
    }
  }
  hybrid_suite::unlocked_rows_apply_and_evolve<HostHybrid<HostDevice>>();
  hybrid_suite::unlocked_rows_apply_and_evolve<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_refused_locks_change_nothing) {
  // E10: a device allocation failure during set_locks (the resident model honours the ledger's fail_after) is
  // refused as a whole; the device's copies of the locked rows are counted.
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  hybrid_suite::refused_locks_change_nothing<HostHybrid<ResidentHostDevice>>(
      hybrid_suite::Construct<HostHybrid<ResidentHostDevice>>{}, [&] { ledger.fail_after = 0; },
      [&] { return ledger.in_use(); });
  CHECK_EQ(ledger.fail_after.load(), -1);
}

TEST(hybrid_host_locked_rows_respect_the_memory_budget) {
  // E10: the device's copies of the locked rows count against the memory budget the offload was sized to
  // (gpu_memory_budget): a lock set whose copies do not fit is refused (std::bad_alloc, nothing changes), one
  // with no rows on the device's boards (the root) is applied.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(hybrid_suite::turn_config());
  const auto hands = hands_for(hybrid_suite::kTurnOop, hybrid_suite::kTurnIp, board);
  size_t base = 0, need = 0;
  std::vector<Solver::NodeLock> locks;
  {
    HostHybrid<ResidentHostDevice> h(tree, board, hands, host_opts(true, 1.0, 2));
    locks = hybrid_suite::device_locks(h, 3);
    base = h.gpu_buffer_bytes();
    h.set_locks(locks);
    need = h.gpu_buffer_bytes() - base;
  }
  CHECK(need > 0);
  // The smallest budget that keeps every board on the device, found by bisection on the fit (resident_bytes is
  // an upper bound of the actual bytes).
  size_t lo = 1, hi = base * 2;  // hi keeps fraction 1
  while (lo + 1 < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    bool full = false;
    try {
      HybridSolverOptions o = host_opts(true, 1.0, 2);
      o.gpu_memory_budget = mid;
      full = HostHybrid<ResidentHostDevice>(tree, board, hands, o).gpu_fraction() == 1.0;
    } catch (const std::runtime_error&) {
    }
    (full ? hi : lo) = mid;
  }
  HybridSolverOptions o = host_opts(true, 1.0, 2);
  o.gpu_memory_budget = hi;
  HostHybrid<ResidentHostDevice> h(tree, board, hands, o);
  CHECK(h.gpu_fraction() == 1.0);
  std::printf("    device bytes %zu, budget %zu (headroom %zu), locked rows need %zu\n", h.gpu_buffer_bytes(), hi,
              hi - h.gpu_buffer_bytes(), need);
  CHECK(h.gpu_buffer_bytes() + need > hi);  // the copies do not fit in the headroom
  std::string err;
  try {
    h.set_locks(locks);
  } catch (const std::bad_alloc& e) {
    err = e.what();
  }
  CHECK(err.find("budget") != std::string::npos);
  CHECK_EQ(h.locked_rows(), size_t(0));
  CHECK_EQ(h.gpu_buffer_bytes(), base);
  std::vector<Solver::NodeLock> root;
  for (const Solver::NodeLock& l : locks)
    if (l.at.node == 0) root.push_back(l);
  CHECK(!root.empty());
  h.set_locks(root);
  CHECK(h.locked_rows() > 0);
  CHECK_EQ(h.gpu_buffer_bytes(), base);
}

TEST(hybrid_host_resident_equals_shared) {
  // A partial offload with interleaved evaluation, strategy reads and set_average_strategy: the resident
  // model syncs its shards back before every host read and forward after the host wrote; it must produce
  // the zero-copy model's bits (a missed sync or range shows up as NaN).
  for (const Spot& sp : spots()) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    HostHybrid<HostDevice> a(tree, board, hands, host_opts(true, 0.5, 4));
    HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(true, 0.5, 2, 5));
    CHECK(a.gpu_enabled() && b.gpu_enabled());
    const int64_t to_host0 = ResidentHostDevice::shard_syncs_to_host.load();
    const int64_t to_dev0 = ResidentHostDevice::shard_syncs_to_device.load();
    a.iterate(5);  // iterations 0-4; the next restart of the average (powers of 4) is at 16
    b.iterate(5);
    CHECK(same_bits(a.exploitability(), b.exploitability()));
    // Read a river strategy on a device board (the first river board of the first turn), then overwrite that
    // instance's average strategy on both and keep training.
    NodeRef river{};
    for (const NodeRef r : a.decision_instances())
      if (a.tree().node(r.node).street == Street::kRiver) {
        river = r;
        break;
      }
    CHECK_EQ(river.board, 0);
    const std::vector<float> sa = a.average_strategy(river), sb = b.average_strategy(river);
    CHECK(sa == sb);
    std::vector<float> uni(sa.size(), 1.0f / float(a.tree().node(river.node).num_children));
    a.set_average_strategy(river, uni.data());
    b.set_average_strategy(river, uni.data());
    a.iterate(3);
    b.iterate(3);
    const double ea = a.exploitability(), eb = b.exploitability();
    std::printf("    %s: expl after 8 it %.6f (shared) vs %.6f (resident)\n", sp.name, ea, eb);
    CHECK(std::isfinite(eb));
    CHECK(same_bits(ea, eb));
    CHECK(same_arrays(a, a.arena(), b.arena()));
    const RootValues ra = a.root_values(), rb = b.root_values();
    for (int p = 0; p < 2; ++p) CHECK(ra.ev[p] == rb.ev[p]);
    CHECK(ResidentHostDevice::shard_syncs_to_host.load() > to_host0);
    CHECK(ResidentHostDevice::shard_syncs_to_device.load() == to_dev0 + 1);
  }
}

TEST(hybrid_host_half_syncs) {
  // Per-half shard syncs (gpu_device.hpp, ShardHalves), with evaluations on the CPU path (gpu_evaluation
  // off): evaluations under the average strategy bring back only the cumulative strategies,
  // current_strategy() only the regrets row it reads, set_average_strategy() sends only the cumulative
  // strategies forward; arena() everything. The halves that are not synced stay NaN on the host
  // (ResidentHostDevice), so a read of the wrong half shows up as NaN; the bits equal the zero-copy model's.
  using R = ResidentHostDevice;
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(hh_turn_config(0.05));
  const auto hands = hands_for(kHhOop, kHhIp, board);
  HybridSolverOptions oa = host_opts(true, 0.5, 3), ob = host_opts(true, 0.5, 3, 2);
  oa.gpu_evaluation = ob.gpu_evaluation = false;
  HostHybrid<HostDevice> a(tree, board, hands, oa);
  HostHybrid<ResidentHostDevice> b(tree, board, hands, ob);
  CHECK(b.gpu_enabled() && !b.gpu_evaluation());
  NodeRef river{};
  for (const NodeRef r : a.decision_instances())
    if (a.tree().node(r.node).street == Street::kRiver) {
      river = r;
      break;
    }
  CHECK_EQ(river.board, 0);  // the first river board of the first turn: offloaded
  a.iterate(4);
  b.iterate(4);
  int64_t h0 = R::shard_bytes_to_host.load(), d0 = R::shard_bytes_to_device.load();
  CHECK(same_bits(a.exploitability(), b.exploitability()));  // best responses: cumulative half
  const int64_t cum = R::shard_bytes_to_host.load() - h0;
  CHECK(cum > 0);
  const auto ra = a.root_values(), rb = b.root_values();  // also the average strategy: nothing to sync
  CHECK(ra.ev[0] == rb.ev[0] && ra.ev[1] == rb.ev[1]);
  const auto cv_a = a.current_values(), cv_b = b.current_values();
  CHECK(same_bits(cv_a[0], cv_b[0]) && same_bits(cv_a[1], cv_b[1]));
  CHECK(a.average_strategy(river) == b.average_strategy(river));
  CHECK_EQ(R::shard_bytes_to_host.load() - h0, cum);
  {
    const size_t n = a.average_strategy(river).size();
    std::vector<float> ca(n), cb(n);
    const int64_t r0 = R::row_bytes_to_host.load();
    a.current_strategy(river, ca.data());
    b.current_strategy(river, cb.data());  // the instance's regrets row only (eng_hybrid_query_copy.md)
    CHECK(ca == cb);
    CHECK_EQ(R::row_bytes_to_host.load() - r0, int64_t(b.layout().node_bytes(ArrayKind::kRegret, river.node)));
  }
  CHECK_EQ(R::shard_bytes_to_host.load() - h0, cum);  // no whole half for a strategy read
  CHECK(R::shard_bytes_to_device.load() == d0);

  // Train, then write an average strategy: only the cumulative half comes back and goes forward, and the
  // device's regrets (never synced back since this iteration) are not overwritten by the host's stale copy.
  a.iterate(2);
  b.iterate(2);
  h0 = R::shard_bytes_to_host.load();
  const int k = a.tree().node(river.node).num_children;
  std::vector<float> uni(a.average_strategy(river).size(), 1.0f / float(k));
  a.set_average_strategy(river, uni.data());
  b.set_average_strategy(river, uni.data());
  CHECK_EQ(R::shard_bytes_to_host.load() - h0, cum);
  a.iterate(3);
  b.iterate(3);
  CHECK_EQ(R::shard_bytes_to_device.load() - d0, cum);
  const double ea = a.exploitability(), eb = b.exploitability();
  CHECK(std::isfinite(eb));
  CHECK(same_bits(ea, eb));
  h0 = R::shard_bytes_to_host.load();
  CHECK(same_arrays(a, a.arena(), b.arena()));  // arena(): the regrets too
  CHECK_EQ(R::shard_bytes_to_host.load() - h0, cum);
  std::printf("    half sync: %lld bytes (cumulative strategies) of %lld\n", (long long)cum,
              (long long)(2 * cum));
}

TEST(hybrid_host_device_evaluation_syncs_nothing) {
  // Evaluations on the device (gpu_evaluation, the default with a device that has evaluation modes): best
  // responses, values and average_cfv read the resident model's own cumulative strategies, so no shard moves
  // back (the host's copies stay NaN) and the host's copies are not poisoned by them; strategy reads still sync
  // their half. A profile written by the host goes forward before the next device evaluation. Values equal the
  // zero-copy model's bitwise, and the CPU path's within the stated rule (hybrid_host_device_evaluation_*).
  using R = ResidentHostDevice;
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(hh_turn_config(0.05));
  const auto hands = hands_for(kHhOop, kHhIp, board);
  HostHybrid<HostDevice> a(tree, board, hands, host_opts(true, 0.5, 3));
  HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(true, 0.5, 3, 2));
  CHECK(a.gpu_evaluation() && b.gpu_evaluation());
  a.iterate(4);
  b.iterate(4);
  const int64_t h0 = R::shard_bytes_to_host.load(), d0 = R::shard_bytes_to_device.load();
  const int64_t s0 = R::shard_syncs_to_host.load();
  const double ea = a.exploitability(), eb = b.exploitability();
  CHECK(std::isfinite(eb));
  CHECK(same_bits(ea, eb));
  const RootValues ra = a.root_values(), rb = b.root_values();
  for (int p = 0; p < 2; ++p) CHECK(ra.ev[p] == rb.ev[p]);
  const auto ca = a.current_values(), cb = b.current_values();
  CHECK(same_bits(ca[0], cb[0]) && same_bits(ca[1], cb[1]));
  int rows = 0;
  bool finite = true;
  b.average_cfv(0, [&](NodeRef, const float* row) {
    ++rows;
    for (int i = 0; i < b.num_hands(0); ++i) finite = finite && std::isfinite(row[i]);
  });
  CHECK(rows > 0 && finite);
  CHECK_EQ(R::shard_bytes_to_host.load(), h0);  // nothing came back
  CHECK_EQ(R::shard_syncs_to_host.load(), s0);
  // A strategy read syncs its row (eng_hybrid_query_copy.md), and a device evaluation after it does not
  // invalidate the host's copy.
  NodeRef river{};
  for (const NodeRef r : a.decision_instances())
    if (a.tree().node(r.node).street == Street::kRiver) {
      river = r;
      break;
    }
  CHECK_EQ(river.board, 0);
  const int64_t rb0 = R::row_bytes_to_host.load();
  const std::vector<float> sa = a.average_strategy(river), sb = b.average_strategy(river);
  const int64_t row = R::row_bytes_to_host.load() - rb0;
  CHECK_EQ(row, int64_t(b.layout().node_bytes(ArrayKind::kCumStrategy, river.node)));
  CHECK_EQ(R::shard_bytes_to_host.load(), h0);
  CHECK(sa == sb);
  CHECK(same_bits(b.exploitability(), ea));
  CHECK(b.average_strategy(river) == sa);  // still current: no NaN, no second sync
  CHECK_EQ(R::row_bytes_to_host.load() - rb0, row);
  CHECK_EQ(R::shard_bytes_to_host.load(), h0);
  // Written by the host (the whole cumulative half comes back first): forward before the device evaluates.
  std::vector<float> uni(sa.size(), 1.0f / float(a.tree().node(river.node).num_children));
  a.set_average_strategy(river, uni.data());
  b.set_average_strategy(river, uni.data());
  const int64_t cum = R::shard_bytes_to_host.load() - h0;
  CHECK(cum > row);
  const double ea2 = a.exploitability(), eb2 = b.exploitability();
  CHECK_EQ(R::shard_bytes_to_device.load() - d0, cum);
  CHECK(same_bits(ea2, eb2));
  CHECK(ea2 != ea);
  // Training then reads its own (forwarded) copy: still the zero-copy model's bits.
  a.iterate(2);
  b.iterate(2);
  CHECK(same_bits(a.exploitability(), b.exploitability()));
  CHECK(same_arrays(a, a.arena(), b.arena()));
  // Evaluation traversals are not in the training statistics.
  b.reset_stats();
  b.iterate(1);
  const HybridStats st0 = b.stats();
  (void)b.exploitability();
  (void)b.root_values();
  const HybridStats st = b.stats();
  CHECK_EQ(st.traversals, 2);
  CHECK_EQ(st.command_buffers, 2);  // a turn root: one turn board, so one part
  CHECK(st.cpu_wait_s == st0.cpu_wait_s && st.gpu_exec_s == st0.gpu_exec_s && st.gpu_busy_s == st0.gpu_busy_s);
  std::printf("    device evaluations: 0 shard bytes back (a strategy read: %lld, a write: %lld)\n", (long long)row,
              (long long)cum);
}

// Live strategy reads (docs/design/eng_hybrid_query_copy.md): the resident model counts what comes back; both
// memory models solve bitwise as if never read.
TEST(hybrid_host_strategy_reads_copy_only_their_rows) {
  using R = ResidentHostDevice;
  hybrid_suite::strategy_reads_copy_only_their_rows<HostHybrid<R>>([] {
    return std::array<int64_t, 3>{R::shard_syncs_to_host.load(), R::rows_to_host.load(), R::row_bytes_to_host.load()};
  });
}
TEST(hybrid_host_reads_between_iterations_change_nothing) {
  hybrid_suite::reads_between_iterations_change_nothing<HostHybrid<HostDevice>>();
  hybrid_suite::reads_between_iterations_change_nothing<HostHybrid<ResidentHostDevice>>();
}
TEST(hybrid_host_concurrent_strategy_reads) {
  hybrid_suite::concurrent_strategy_reads<HostHybrid<HostDevice>>();
  hybrid_suite::concurrent_strategy_reads<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_device_evaluation_full_offload_is_cpu_bitwise) {
  // Every river board on the device and one CPU river segment: the device's evaluation sums the boards in the
  // order CpuSolver does, with CpuSolver's arithmetic, so device evaluations equal the CPU path bitwise.
  for (const Spot& sp : spots()) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    HybridSolverOptions o = host_opts(true, 1.0, 4, 3);
    o.river_segments = 1;
    HostHybrid<ResidentHostDevice> h(tree, board, hands, o);
    for (const int it : {1, 8, 30}) {
      h.iterate(it - int(h.iterations()));
      const hybrid_suite::EvalDiff d = hybrid_suite::compare_eval_paths(h);
      std::printf("    %s it %d: device == cpu path bitwise: %d (max |diff| / pot %.1e)\n", sp.name, it,
                  int(d.bitwise), d.max());
      CHECK(d.bitwise);
    }
  }
}

TEST(hybrid_host_device_evaluation_matches_cpu_path) {
  // The suite body (CUDA runs it too): partial and full offload, automatic river segments, early / mid / late,
  // raked, a written profile. Same arithmetic as the CPU, so only the f64 association of the board sums
  // differs (device boards in one partial sum, the CPU's segments in others).
  hybrid_suite::device_evaluation_matches_cpu_path<HostHybrid<ResidentHostDevice>>(1e-9);
}

TEST(hybrid_host_partial_offload_matches_cpu) {
  // The default split (35%): CPU segments and the device's boards are summed in separate f64 partial slots,
  // so the iterates may differ from CpuSolver's in the last bits; the values agree closely.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(hh_turn_config());
  const auto hands = hands_for(kHhOop, kHhIp, board);
  CpuSolverOptions co;
  co.use_isomorphism = true;
  co.num_threads = 4;
  CpuSolver cpu(tree, board, hands, co);
  HostHybrid<HostDevice> h(tree, board, hands, host_opts(true, -1));
  CHECK_NEAR(h.gpu_fraction(), kDefaultGpuFraction, 0.05);
  cpu.iterate(50);
  h.iterate(50);
  const double ec = cpu.exploitability(), eh = h.exploitability();
  std::printf("    50 it: expl hybrid(host) %.7f vs cpu %.7f\n", eh, ec);
  CHECK_NEAR(eh, ec, 1e-4 * ec);
}

TEST(hybrid_host_deterministic) {
  // Neither the CPU thread count nor the part split changes a bit.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  HostHybrid<HostDevice> a(tree, board, hands, host_opts(true, 0.5, 1, 1));
  HostHybrid<HostDevice> b(tree, board, hands, host_opts(true, 0.5, 6, 4));
  HostHybrid<ResidentHostDevice> c(tree, board, hands, host_opts(true, 0.5, 3, 9));
  a.iterate(8);
  b.iterate(8);
  c.iterate(8);
  CHECK(same_arrays(a, a.arena(), b.arena()));
  CHECK(same_arrays(a, a.arena(), c.arena()));
  CHECK(same_bits(a.exploitability(), b.exploitability()));
  CHECK(same_bits(a.exploitability(), c.exploitability()));
}

// E7c: continuing from a saved state (HybridSolver::state_arena / set_iterations) on both memory models. The
// resident model poisons the host's shard copies while the device owns them, so an import that skipped the
// forward sync (or a host read that skipped the sync back) turns into NaN instead of passing.
TEST(hybrid_host_continuation_is_bitwise) {
  hybrid_suite::continuation_is_bitwise<HostHybrid<HostDevice>>();
  const int64_t to_dev0 = ResidentHostDevice::shard_syncs_to_device.load();
  hybrid_suite::continuation_is_bitwise<HostHybrid<ResidentHostDevice>>();
  CHECK(ResidentHostDevice::shard_syncs_to_device.load() > to_dev0);  // the imports went to the device
}
TEST(hybrid_host_continuation_across_backends) {
  hybrid_suite::continuation_across_backends<HostHybrid<HostDevice>>();
  hybrid_suite::continuation_across_backends<HostHybrid<ResidentHostDevice>>();
}
TEST(hybrid_host_state_import_syncs_once) {
  // An import marks both halves written: one forward sync before the next traversal, and none back (the host's
  // copy is current). A second state_arena() before iterating moves nothing either.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(hh_turn_config());
  const auto hands = hands_for(kHhOop, kHhIp, board);
  HostHybrid<ResidentHostDevice> a(tree, board, hands, host_opts(true, 0.5, 2));
  HostHybrid<ResidentHostDevice> b(tree, board, hands, host_opts(true, 0.5, 2));
  a.iterate(4);
  b.iterate(1);
  const Arena& sa = a.arena();
  const int64_t up0 = ResidentHostDevice::shard_syncs_to_host.load();
  const int64_t down0 = ResidentHostDevice::shard_syncs_to_device.load();
  Arena& dst = b.state_arena();  // b trained: its shards come back first (one sync), then the host owns them
  CHECK(ResidentHostDevice::shard_syncs_to_host.load() == up0 + 1);
  const TreeLayout& L = b.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    std::memcpy(dst.at<std::byte>(L.region_offset(k)), sa.at<std::byte>(L.region_offset(k)), L.region_bytes(k));
  (void)b.state_arena();
  b.set_iterations(a.iterations());
  CHECK(same_arrays(b, b.arena(), sa));  // host reads need no sync
  CHECK(ResidentHostDevice::shard_syncs_to_host.load() == up0 + 1);
  CHECK(ResidentHostDevice::shard_syncs_to_device.load() == down0);
  a.iterate(2);
  b.iterate(2);
  CHECK(ResidentHostDevice::shard_syncs_to_device.load() == down0 + 1);
  CHECK(same_bits(a.exploitability(), b.exploitability()));
  CHECK(same_arrays(a, a.arena(), b.arena()));
}

TEST(hybrid_host_stats_and_fallbacks) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(hh_turn_config());
  const auto hands = hands_for(kHhOop, kHhIp, board);
  {  // Flop: parts split the turn boards.
    const auto fb = cards("QsJh2h");
    const ActionTree ft(brute_flop_config());
    HostHybrid<HostDevice> h(ft, fb, hands_for(kBruteFlopOop, kBruteFlopIp, fb), host_opts(false, 0.5, 4, 3));
    CHECK(h.gpu_enabled());
    CHECK(h.gpu_device() == "host");
    CHECK_EQ(h.gpu_lanes(), 4);
    CHECK(h.gpu_buffer_bytes() > 0);
    CHECK_EQ(h.gpu_host_buffer_bytes(), h.gpu_buffer_bytes());  // a host device: its buffers are host memory
    CHECK(h.memory_bytes() > h.arena_bytes() + h.gpu_buffer_bytes());
    h.iterate(2);
    h.reset_stats();
    h.iterate(5);
    const HybridStats st = h.stats();
    CHECK_EQ(st.traversals, 10);
    CHECK_EQ(st.command_buffers, 30);
    CHECK(st.gpu_boards > 0 && st.gpu_boards < st.total_boards);
    CHECK(st.gpu_busy_s > 0 && st.gpu_busy_s <= st.gpu_exec_s + 1e-6);  // union <= sum (ns truncation)
    CHECK(st.cpu_offload_s > 0 && st.river_wall_s > 0);
  }
  {  // No board rounds to the device: CPU-only, no device object.
    HostHybrid<ResidentHostDevice> h(tree, board, hands, host_opts(false, 0.0));
    CHECK(!h.gpu_enabled());
    CHECK(h.gpu_device().empty());
    CHECK_EQ(h.gpu_buffer_bytes(), size_t(0));
    h.iterate(2);
    CHECK_EQ(h.stats().traversals, 0);
  }
  {  // River root.
    const auto rb = cards("QsJh2h8d3c");
    const ActionTree rt(river_config(100, 300, "50%,a", "60%"));
    HostHybrid<HostDevice> h(rt, rb, hands_for(kHhOop, kHhIp, rb), host_opts(false, 0.5));
    CHECK(!h.gpu_enabled());
  }
  // Options.
  bool threw = false;
  try {
    HostHybrid<HostDevice> h(tree, board, hands, host_opts(false, 1.5));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    HybridSolverOptions o = host_opts(false, 0.5);
    o.gpu_lanes = 3;
    HostHybrid<HostDevice> h(tree, board, hands, o);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(hybrid_host_device_failure_is_fatal) {
  // A failed part surfaces as std::runtime_error from iterate(), and the solver stays unusable.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  HostHybrid<HostDevice> h(tree, board, hands, host_opts(false, 0.5, 4, 2));
  h.iterate(1);
  HostDevice::fail_after = 1;  // the second part of the next traversal
  int threw = 0;
  for (int k = 0; k < 2; ++k) {
    try {
      h.iterate(1);
    } catch (const std::runtime_error& e) {
      threw += std::strstr(e.what(), "GPU command buffer failed") != nullptr;
    }
  }
  HostDevice::fail_after = -1;
  CHECK_EQ(threw, 2);
}

TEST(hybrid_host_memory_budget) {
  // gpu_memory_budget (§5.2's capacity rule) on a resident device: the largest fraction that fits, deterministic
  // for a given budget; the device's memory stays within it; too small a budget throws. A zero-copy device
  // (Metal's model) ignores it.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const size_t full = HostHybrid<ResidentHostDevice>(tree, board, hands, host_opts(true, 1.0)).gpu_buffer_bytes();
  HybridSolverOptions o = host_opts(true, 1.0, 4, 3);
  o.gpu_memory_budget = full / 2;
  HostHybrid<ResidentHostDevice> a(tree, board, hands, o);
  HostHybrid<ResidentHostDevice> b(tree, board, hands, o);
  HostHybrid<HostDevice> z(tree, board, hands, o);  // zero-copy: no cap
  std::printf("    full offload %zu bytes; budget %zu: gpu %.1f%%, %zu bytes\n", full, o.gpu_memory_budget,
              100 * a.gpu_fraction(), a.gpu_buffer_bytes());
  CHECK(a.gpu_fraction() > 0.2 && a.gpu_fraction() < 0.8);
  CHECK(a.gpu_buffer_bytes() <= o.gpu_memory_budget);
  CHECK(z.gpu_fraction() == 1.0);
  // Still CpuSolver's values (partial offload, separate f64 partial slots: last bits may differ), and
  // deterministic.
  CpuSolverOptions co;
  co.use_isomorphism = true;
  co.num_threads = 4;
  CpuSolver cpu(tree, board, hands, co);
  cpu.iterate(12);
  a.iterate(12);
  b.iterate(12);
  const double ec = cpu.exploitability(), ea = a.exploitability();
  CHECK(std::isfinite(ea));
  CHECK_NEAR(ea, ec, 1e-4 * ec);
  CHECK(same_bits(ea, b.exploitability()));
  CHECK(same_arrays(a, a.arena(), b.arena()));
  // A budget for less than one board.
  o.gpu_memory_budget = 1024;
  std::string err;
  try {
    HostHybrid<ResidentHostDevice> tiny(tree, board, hands, o);
  } catch (const std::runtime_error& e) {
    err = e.what();
  }
  CHECK(err.find("memory budget") != std::string::npos);
}

TEST(hybrid_host_device_memory_is_shared) {
  // Process-wide device memory (src/hybrid/device_memory.hpp): resident devices built at the same time split
  // the modelled capacity in setup order instead of both planning for all of it; their memory is returned on
  // destruction. An allocation failure during setup throws cleanly (memory returned, setup gate released),
  // and the next setup works.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  const size_t before = ledger.in_use();
  const size_t full =
      HostHybrid<ResidentHostDevice>(tree, board, hands, host_opts(true, 1.0)).gpu_buffer_bytes();
  CHECK_EQ(ledger.in_use(), before);
  const size_t cap = before + full + full / 2;
  ResidentHostDevice::memory_capacity = cap;
  {
    std::unique_ptr<HostHybrid<ResidentHostDevice>> a, b;
    std::thread ta([&] {
      a = std::make_unique<HostHybrid<ResidentHostDevice>>(tree, board, hands, host_opts(true, 1.0, 2));
    });
    std::thread tb([&] {
      b = std::make_unique<HostHybrid<ResidentHostDevice>>(tree, board, hands, host_opts(true, 1.0, 2));
    });
    ta.join();
    tb.join();
    const size_t sum = a->gpu_buffer_bytes() + b->gpu_buffer_bytes();
    std::printf("    capacity %zu: gpu %.1f%% (%zu bytes) + %.1f%% (%zu bytes)\n", cap,
                100 * a->gpu_fraction(), a->gpu_buffer_bytes(), 100 * b->gpu_fraction(),
                b->gpu_buffer_bytes());
    CHECK(before + sum <= cap);
    CHECK_EQ(ledger.in_use(), before + sum);
    const double hi = std::max(a->gpu_fraction(), b->gpu_fraction()),
                 lo = std::min(a->gpu_fraction(), b->gpu_fraction());
    CHECK(hi == 1.0);             // the first setup took what it needed
    CHECK(lo > 0.1 && lo < 0.8);  // the second the rest
    a->iterate(2);
    b->iterate(2);
    CHECK(std::isfinite(a->exploitability()) && std::isfinite(b->exploitability()));
    // Nothing left for a third: too small a share for a board throws (HuBackend falls back to cpu).
    std::string err;
    try {
      HostHybrid<ResidentHostDevice> c(tree, board, hands, host_opts(true, 1.0, 2));
      err = c.gpu_fraction() < lo ? "small" : "";
    } catch (const std::runtime_error& e) {
      err = e.what();
    }
    CHECK(!err.empty());
  }
  CHECK_EQ(ledger.in_use(), before);
  // An injected allocation failure at setup.
  ledger.fail_after = 0;
  std::string err;
  try {
    HostHybrid<ResidentHostDevice> f(tree, board, hands, host_opts(true, 1.0, 2));
  } catch (const std::runtime_error& e) {
    err = e.what();
  }
  CHECK(err.find("test-induced device allocation failure") != std::string::npos);
  CHECK_EQ(ledger.fail_after.load(), -1);
  CHECK_EQ(ledger.in_use(), before);
  {
    HostHybrid<ResidentHostDevice> g(tree, board, hands, host_opts(true, 1.0, 2));  // the gate is free
    CHECK(g.gpu_fraction() == 1.0);
    CHECK_EQ(ledger.in_use(), before + g.gpu_buffer_bytes());
  }
  ResidentHostDevice::memory_capacity = 0;
  CHECK_EQ(ledger.in_use(), before);
}

TEST(hybrid_partial_sums_vector_aligned) {
  // CpuEngine::offload_task (the hybrid's reduce of the offloaded boards) reads RiverPlan::partial through
  // Eigen::Map<..., Aligned64>: the storage must be kVectorAlign-aligned on every target. Eigen's own
  // aligned_allocator only gives EIGEN_MAX_ALIGN_BYTES (16 on NEON, 32 on AVX2), which trips Eigen's
  // "data is not aligned" assert in builds without NDEBUG; plain std::vector faults on AVX-512 (vmovapd).
  using Partial = decltype(detail::CpuEngine::RiverPlan::partial);
  constexpr size_t kAlign = platform::PlatformTraits::kVectorAlign;
  static_assert(kAlign == 64);
  int misaligned = 0;
  for (size_t n : {size_t(1), size_t(7), size_t(64), size_t(1000), size_t(4099), size_t(1) << 16, size_t(1) << 20}) {
    for (int k = 0; k < 8; ++k) {
      Partial v(n + size_t(k), 0.0);
      misaligned += reinterpret_cast<std::uintptr_t>(v.data()) % kAlign != 0;
    }
  }
  CHECK_EQ(misaligned, 0);
}
