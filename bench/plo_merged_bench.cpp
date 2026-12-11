// plo_merged_bench (docs/design/pl1m.md §6, §8): the flush-dead merged index's lookup cost (plo_scope.md §9.2's
// risk) and its long exhaustive checks.
//
//   plo_merged_bench [--boards N] [--seed S] [--cards K]
//       Timing, one thread, per street, for PLO4 / PLO5 / PLO6 (or only K): construction; prepare(board) warm
//       (N boards cycled) and cold (a fresh board per call); MergedBoard::local over a hand list in random order;
//       rank_live (every live hand of a board, colex order: ms per board); index(hole, board) from scratch on
//       random deals; unindex. Then the index computations of one ES traversal on fresh deals (3 cold prepares
//       + 3 x seats lookups, HU and 6-max). Prints G5's verdicts for PLO4 (prepared <= 100 ns per hand, whole
//       board <= 200 ms, HU ES traversal <= 750 ns).
//   plo_merged_bench --memory [--cards K]
//       The RSS growth of building each uncached MergedIndexer, first thing in the process (so no build reuses
//       pages freed earlier); an upper bound on what the indexer keeps (construction's transient map included).
//   plo_merged_bench --counts --cards K --street flop|turn|river [--threads T]
//       G1 / G3: every board class, every live hand: the naive key of tests/merged_oracle.hpp against the local
//       id must be a bijection onto [0, classes_on_board); the sum of distinct keys must equal total_classes().
//   plo_merged_bench --roundtrip --cards K --street flop|turn|river [--threads T]
//       G2: index(unindex(id)) == id for every id.
//   plo_merged_bench --smoke
//       CTest: --counts and --roundtrip on the first 40 board classes of each PLO4 street, and one timing pass.
// Exit 1 on any mismatch or a failed gate.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"
#include "merged_oracle.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using gs::Card;
using gs::CardMask;
using gs::HoleCards;

double secs(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

volatile uint64_t g_sink = 0;

const char* const kStreet[3] = {"flop", "turn", "river"};

std::vector<Card> deal(std::mt19937_64& rng, int n, CardMask& used) {
  std::vector<Card> out;
  while (int(out.size()) < n) {
    const Card c = Card(rng() % 52);
    if ((used >> c) & 1) continue;
    used |= CardMask{1} << c;
    out.push_back(c);
  }
  return out;
}

struct Args {
  bool counts = false, roundtrip = false, smoke = false, memory = false;
  int cards = 0;  // 0: all of 4..6 (timing)
  int street = -1;
  int boards = 32;
  int threads = 4;
  uint64_t seed = 1;
  uint64_t limit = ~0ull;  // board classes for --counts / --roundtrip (smoke)
};

// Runs f(board_class) over [0, n) on `threads` threads; returns false if any call returned false.
template <class F>
bool parallel_boards(uint64_t n, int threads, F&& f) {
  std::atomic<uint64_t> next{0};
  std::atomic<bool> ok{true};
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t)
    pool.emplace_back([&] {
      for (uint64_t b; (b = next.fetch_add(1)) < n;)
        if (!f(b)) ok = false;
    });
  for (auto& th : pool) th.join();
  return ok;
}

bool run_counts(int K, int n, int threads, uint64_t limit) {
  const auto t0 = Clock::now();
  const gs::MergedIndexer& mi = gs::merged_indexer(K, n);
  const gs::RoundIndexer& bi = gs::board_indexer(n);
  const uint64_t nb = std::min<uint64_t>(bi.total_classes(), limit);
  std::atomic<uint64_t> distinct{0}, hands{0};
  std::mutex io;
  const bool ok = parallel_boards(nb, threads, [&](uint64_t b) {
    const std::vector<Card> board = bi.unindex(b).canonical;
    const gs::MergedBoard mb = mi.prepare(board);
    const gs::test::NaiveBoard nb2(board);
    std::vector<std::pair<uint64_t, uint64_t>> key_of(mb.size(), {~0ull, ~0ull});
    uint64_t bad = 0, h_count = 0;
    gs::HandSpace(K).for_each_live(mb.board_mask(), [&](gs::HandIndex, const HoleCards& h) {
      ++h_count;
      const uint32_t l = mb.local(h);
      if (l >= mb.size()) {
        ++bad;
        return;
      }
      const auto k = nb2.key(h);
      if (key_of[l].first == ~0ull) key_of[l] = k;
      else if (key_of[l] != k) ++bad;
    });
    uint64_t filled = 0;
    for (const auto& k : key_of) filled += k.first != ~0ull;
    std::sort(key_of.begin(), key_of.end());
    const uint64_t uniq = uint64_t(std::unique(key_of.begin(), key_of.end()) - key_of.begin());
    distinct += uniq;
    hands += h_count;
    if (bad || filled != mb.size() || uniq != mb.size() || mb.board_class() != b) {
      std::lock_guard<std::mutex> lk(io);
      std::fprintf(stderr, "counts: board class %llu: %llu bad, %llu of %u ids hit, %llu distinct keys\n",
                   (unsigned long long)b, (unsigned long long)bad, (unsigned long long)filled, mb.size(),
                   (unsigned long long)uniq);
      return false;
    }
    return true;
  });
  const uint64_t want = limit == ~0ull ? mi.total_classes() : mi.board_offset(nb);
  const bool pass = ok && distinct.load() == want;
  std::printf("counts K=%d %s: %llu board classes, %llu hands, %llu distinct naive classes, ranker %llu: %s "
              "(%.1f s, %d threads)\n",
              K, kStreet[n - 3], (unsigned long long)nb, (unsigned long long)hands.load(),
              (unsigned long long)distinct.load(), (unsigned long long)want, pass ? "PASS" : "FAIL", secs(t0),
              threads);
  return pass;
}

bool run_roundtrip(int K, int n, int threads, uint64_t limit) {
  const auto t0 = Clock::now();
  const gs::MergedIndexer& mi = gs::merged_indexer(K, n);
  const uint64_t nb = std::min<uint64_t>(mi.board_classes(), limit);
  std::atomic<uint64_t> ids{0};
  std::mutex io;
  const bool ok = parallel_boards(nb, threads, [&](uint64_t b) {
    const uint64_t lo = mi.board_offset(b), hi = mi.board_offset(b + 1);
    for (uint64_t id = lo; id < hi; ++id) {
      const gs::MergedClass mc = mi.unindex(id);
      if (mc.board_class != b || mi.index(mc.hole.cards(), mc.board) != id) {
        std::lock_guard<std::mutex> lk(io);
        std::fprintf(stderr, "roundtrip: id %llu fails\n", (unsigned long long)id);
        return false;
      }
    }
    ids += hi - lo;
    return true;
  });
  std::printf("roundtrip K=%d %s: %llu ids of %llu board classes: %s (%.1f s, %d threads)\n", K, kStreet[n - 3],
              (unsigned long long)ids.load(), (unsigned long long)nb, ok ? "PASS" : "FAIL", secs(t0), threads);
  return ok;
}

// One (K, street) timing row; returns false if a PLO4 gate fails.
bool time_row(int K, int n, int boards, uint64_t seed) {
  const auto tc = Clock::now();
  const gs::MergedIndexer& mi = gs::merged_indexer(K, n);
  const double build_s = secs(tc);
  std::mt19937_64 rng(seed);
  std::vector<std::vector<Card>> bs;
  for (int i = 0; i < boards; ++i) {
    CardMask used = 0;
    bs.push_back(deal(rng, n, used));
  }
  const gs::HandSpace hs(K);

  // prepare(board): warm (the same `boards` boards cycled) and cold (a fresh random board every call, as ES sees).
  const int prep_reps = 20000;
  auto t0 = Clock::now();
  uint64_t sink = 0;
  for (int r = 0; r < prep_reps; ++r) sink += mi.prepare(bs[size_t(r % boards)]).offset();
  const double prep_ns = secs(t0) * 1e9 / prep_reps;
  std::vector<std::array<Card, 5>> cold(200000);
  for (auto& b : cold) {
    CardMask used = 0;
    const auto d = deal(rng, n, used);
    std::copy(d.begin(), d.end(), b.begin());
  }
  t0 = Clock::now();
  for (const auto& b : cold) sink += mi.prepare(std::span<const Card>(b.data(), size_t(n))).offset();
  const double cold_ns = secs(t0) * 1e9 / double(cold.size());

  // rank_live: every live hand of each board (colex order).
  std::vector<uint32_t> out(hs.live_count(gs::mask_of(bs[0])));
  double live_s = 0;
  uint64_t live_hands = 0;
  for (const auto& b : bs) {
    const gs::MergedBoard mb = mi.prepare(b);
    t0 = Clock::now();
    mb.rank_live(out);
    live_s += secs(t0);
    live_hands += out.size();
    sink += out[out.size() / 2];
  }
  const double live_ms = live_s * 1e3 / boards, live_ns = live_s * 1e9 / double(live_hands);

  // local over a hand list in random order (a third of the live hands of each board, shuffled).
  double rnd_s = 0;
  uint64_t rnd_hands = 0;
  for (const auto& b : bs) {
    const gs::MergedBoard mb = mi.prepare(b);
    std::vector<HoleCards> list;
    hs.for_each_live(mb.board_mask(), [&](gs::HandIndex i, const HoleCards& h) {
      if (i % 3 == 0 && list.size() < 200000) list.push_back(h);
    });
    std::shuffle(list.begin(), list.end(), rng);
    t0 = Clock::now();
    for (const auto& h : list) sink += mb.local(h);
    rnd_s += secs(t0);
    rnd_hands += list.size();
  }
  const double rnd_ns = rnd_s * 1e9 / double(rnd_hands);

  // From scratch on random deals: index(hole, board) (validation, board class, prepare, local).
  const int deals = 200000;
  std::vector<std::vector<Card>> dh(4096), db(4096);
  for (size_t i = 0; i < dh.size(); ++i) {
    CardMask used = 0;
    db[i] = deal(rng, n, used);
    dh[i] = deal(rng, K, used);
  }
  t0 = Clock::now();
  for (int i = 0; i < deals; ++i) sink += mi.index(dh[size_t(i) & 4095], db[size_t(i) & 4095]);
  const double scratch_ns = secs(t0) * 1e9 / deals;

  // unindex on random ids.
  const int un = 50000;
  t0 = Clock::now();
  for (int i = 0; i < un; ++i) sink += mi.unindex(rng() % mi.total_classes()).local;
  const double unindex_ns = secs(t0) * 1e9 / un;
  g_sink = g_sink + sink;

  std::printf("| PLO%d %-5s | %14llu | %5zu | %6.2f | %7.0f | %7.0f | %6.1f | %7.2f | %8.2f | %7.0f | %7.0f |\n", K,
              kStreet[n - 3], (unsigned long long)mi.total_classes(), mi.num_signatures(), build_s, prep_ns, cold_ns,
              rnd_ns, live_ns, live_ms, scratch_ns, unindex_ns);
  if (K != 4) return true;
  const bool pass = rnd_ns <= 100 && live_ns <= 100 && live_ms <= 200;
  if (!pass) std::printf("  G5 FAIL for PLO4 %s\n", kStreet[n - 3]);
  return pass;
}

// The index computations of one ES traversal (plo_scope.md §4.1.3: per traversal, the deal, two evaluations and
// the bucket computations): on fresh random deals (each used once, so every board is cold), prepare the flop,
// turn and river from scratch and look up every seat on each: 3 prepares + 3 x seats locals. Returns ns per
// traversal.
double es_traversal_ns(int K, int seats, uint64_t seed) {
  const gs::MergedIndexer* mis[3] = {&gs::merged_indexer(K, 3), &gs::merged_indexer(K, 4), &gs::merged_indexer(K, 5)};
  std::mt19937_64 rng(seed);
  struct Deal {
    std::array<Card, 5> board;
    std::array<HoleCards, 6> hands;
  };
  std::vector<Deal> deals(200000);
  for (auto& d : deals) {
    CardMask used = 0;
    const auto b = deal(rng, 5, used);
    std::copy(b.begin(), b.end(), d.board.begin());
    for (int s = 0; s < seats; ++s) d.hands[size_t(s)] = *gs::make_hole_cards(deal(rng, K, used));
  }
  uint64_t sink = 0;
  const auto t0 = Clock::now();
  for (const auto& d : deals)
    for (int n = 3; n <= 5; ++n) {
      const gs::MergedBoard mb = mis[n - 3]->prepare(std::span<const Card>(d.board.data(), size_t(n)));
      for (int s = 0; s < seats; ++s) sink += mb.index(d.hands[size_t(s)]);
    }
  const double ns = secs(t0) * 1e9 / double(deals.size());
  g_sink = g_sink + sink;
  return ns;
}

// Resident memory now (bytes; 0 where unsupported). For the indexer memory row: the RSS growth of building one
// uncached MergedIndexer after board_indexer(n) is built.
uint64_t rss_bytes() {
#if defined(__linux__)
  if (FILE* f = std::fopen("/proc/self/statm", "r")) {
    unsigned long long pages = 0, resident = 0;
    const int got = std::fscanf(f, "%llu %llu", &pages, &resident);
    std::fclose(f);
    if (got == 2) return resident * uint64_t(sysconf(_SC_PAGESIZE));
  }
  return 0;
#elif defined(__APPLE__)
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, task_info_t(&info), &count) != KERN_SUCCESS) return 0;
  return info.resident_size;
#else
  return 0;
#endif
}

void memory_rows(int cards) {
  std::printf("| Indexer | Board classes | Signatures | RSS growth MB |\n|---|---:|---:|---:|\n");
  // All kept alive to the end, so no build reuses pages an earlier one freed.
  std::vector<std::unique_ptr<gs::MergedIndexer>> keep;
  for (int K = 4; K <= 6; ++K) {
    if (cards && K != cards) continue;
    for (int n = 3; n <= 5; ++n) {
      (void)gs::board_indexer(n).total_classes();
      const uint64_t before = rss_bytes();
      keep.push_back(std::make_unique<gs::MergedIndexer>(K, n));
      const gs::MergedIndexer* mi = keep.back().get();
      const uint64_t after = rss_bytes();
      std::printf("| PLO%d %-5s | %llu | %zu | %.1f |\n", K, kStreet[n - 3], (unsigned long long)mi->board_classes(),
                  mi->num_signatures(), after > before ? double(after - before) / 1e6 : 0.0);
    }
  }
}

bool run_timing(const Args& a) {
  std::printf("plo_merged_bench: one thread, %d random boards per row, seed %llu\n\n", a.boards,
              (unsigned long long)a.seed);
  std::printf("| Row | Classes | Sigs | Build s | prepare ns (warm) | prepare ns (cold) | local ns (random) | "
              "rank_live ns/hand | ms/board | index() ns | unindex ns |\n"
              "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n");
  bool ok = true;
  for (int K = 4; K <= 6; ++K) {
    if (a.cards && K != a.cards) continue;
    for (int n = 3; n <= 5; ++n) {
      if (a.street >= 0 && n != a.street + 3) continue;
      // PLO6 boards hold up to 14M live hands: fewer boards.
      ok &= time_row(K, n, K == 6 ? std::max(1, a.boards / 8) : a.boards, a.seed);
    }
  }
  std::printf("\nES traversal (fresh deal each; 3 cold prepares + 3 x seats lookups), ns per traversal:\n\n"
              "| Variant | 3 prepares only | HU (2 seats, 6 lookups) | 6-max (6 seats, 18 lookups) |\n"
              "|---|---:|---:|---:|\n");
  bool es_ok = true;
  for (int K = 4; K <= 6; ++K) {
    if (a.cards && K != a.cards) continue;
    const double boards_only = es_traversal_ns(K, 0, a.seed), hu = es_traversal_ns(K, 2, a.seed),
                 six = es_traversal_ns(K, 6, a.seed);
    std::printf("| PLO%d | %.0f | %.0f | %.0f |\n", K, boards_only, hu, six);
    if (K == 4) es_ok = hu <= 750;
  }
  std::printf("\nG5 (PLO4: local <= 100 ns per hand, whole board <= 200 ms; HU ES traversal <= 750 ns, half of the "
              "1.5 us per traversal budget): %s\n",
              ok && es_ok ? "PASS" : "FAIL");
  return ok && es_ok;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string s = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", s.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (s == "--counts") a.counts = true;
    else if (s == "--roundtrip") a.roundtrip = true;
    else if (s == "--smoke") a.smoke = true;
    else if (s == "--memory") a.memory = true;
    else if (s == "--cards") a.cards = std::atoi(next());
    else if (s == "--street") {
      const std::string v = next();
      a.street = v == "flop" ? 0 : v == "turn" ? 1 : v == "river" ? 2 : -2;
    } else if (s == "--boards") a.boards = std::max(1, std::atoi(next()));
    else if (s == "--threads") a.threads = std::max(1, std::atoi(next()));
    else if (s == "--seed") a.seed = std::strtoull(next(), nullptr, 10);
    else {
      std::fprintf(stderr, "unknown argument %s (see the header of bench/plo_merged_bench.cpp)\n", s.c_str());
      return 2;
    }
  }
  if (a.street == -2 || (a.cards && (a.cards < 4 || a.cards > 6))) {
    std::fprintf(stderr, "--cards 4..6, --street flop|turn|river\n");
    return 2;
  }
  if (a.smoke) {
    bool ok = true;
    for (int n = 3; n <= 5; ++n) {
      ok &= run_counts(4, n, 2, 40);
      ok &= run_roundtrip(4, n, 2, 40);
    }
    Args t;
    t.cards = 4;
    t.boards = 2;
    std::printf("\n");
    run_timing(t);  // smoke: timings are printed, the gate is not enforced on CI machines
    return ok ? 0 : 1;
  }
  if (a.memory) {
    memory_rows(a.cards);
    return 0;
  }
  if (a.counts || a.roundtrip) {
    if (!a.cards || a.street < 0) {
      std::fprintf(stderr, "--counts / --roundtrip need --cards and --street\n");
      return 2;
    }
    bool ok = true;
    if (a.counts) ok &= run_counts(a.cards, a.street + 3, a.threads, a.limit);
    if (a.roundtrip) ok &= run_roundtrip(a.cards, a.street + 3, a.threads, a.limit);
    return ok ? 0 : 1;
  }
  return run_timing(a) ? 0 : 1;
}
