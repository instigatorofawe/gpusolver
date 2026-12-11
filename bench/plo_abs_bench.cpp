// plo_abs_bench (docs/design/pl9.md §8): the Omaha abstraction's lookup cost (G1, the roadmap row's "<= 200 ms
// per board for the all-hand bucket lookup") and its feature kernel's cost per board (the full build's estimate).
//
//   plo_abs_bench [--boards N] [--seed S] [--file F]
//       Lookup timing, one thread, PLO4, on a synthetic full-size abstraction (every board class of every street;
//       random bucket values: the lookup cost does not depend on them; about 2.7 GB), or on the full-size file F
//       (read without the hash checks): per street, board_buckets
//       (every live hand of a board, prepare included) on N random raw boards (ms per board, mean and max);
//       prepare cold; a prepared lookup; then the lookups of one ES traversal on fresh deals (3 cold prepares,
//       HU: 2 seats x 3 streets, 6-max: 6 x 3, with the table reads). Prints G1's verdict (max <= 200 ms).
//   plo_abs_bench --kernel [--cards K] [--boards N] [--flop-runouts R]
//       Feature cost per board: the river kernel (full and lean), a turn board's features (48 runouts), a flop
//       board's features (R runouts, default all 1,176), and the extrapolated core-hours of a full-size build.
//   plo_abs_bench --smoke
//       CTest: a synthetic abstraction on a few boards; board_buckets against per-hand lookups; one pass of each
//       timing on it. Exit 1 on any mismatch or a failed gate.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/abs/omaha_features.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace gs;
using namespace gs::cardabs;
namespace om = gs::cardabs::omaha;

double secs(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }
volatile uint64_t g_sink = 0;

std::vector<Card> random_cards(int n, CardMask dead, std::mt19937_64& rng) {
  std::vector<Card> v;
  while (int(v.size()) < n) {
    const Card c = Card(rng() % kNumCards);
    if ((dead >> c) & 1) continue;
    dead |= CardMask{1} << c;
    v.push_back(c);
  }
  return v;
}

CardMask mask_of(std::span<const Card> c) {
  CardMask m = 0;
  for (const Card x : c) m |= CardMask{1} << x;
  return m;
}

// A synthetic abstraction: per street all boards or the given lists; random entries below the bucket bound.
OmahaAbstraction synthetic(int k, const std::array<std::vector<uint64_t>, 3>* lists, uint64_t seed) {
  OmahaAbstractionParts p;
  p.hole_cards = k;
  for (const Street s : kStreets) {
    const int n = int(s) + 2;
    const MergedIndexer& mi = merged_indexer(k, n);
    OmahaStreetPart& sp = p.streets[size_t(slot(s))];
    sp.board_local = s == Street::kFlop;
    sp.buckets_per_board = sp.board_local ? 64 : 0;
    sp.buckets = sp.board_local ? 0 : 2000;
    sp.all_boards = lists == nullptr;
    uint64_t entries = mi.total_classes(), covered = mi.board_classes();
    if (lists) {
      sp.coverage = (*lists)[size_t(slot(s))];
      entries = 0;
      for (const uint64_t b : sp.coverage) entries += mi.classes_on_board(b);
      covered = sp.coverage.size();
    }
    const uint32_t bound = sp.board_local ? 64 : 2000;
    sp.table.resize(entries);
    uint64_t x = seed + uint64_t(n);
    for (auto& v : sp.table) {
      x = x * 6364136223846793005ull + 1442695040888963407ull;
      v = uint16_t((x >> 33) % bound);
    }
    sp.dim = s == Street::kRiver ? 8 : 48;
    const uint64_t rows = sp.board_local ? covered * 64 : 2000;
    sp.centroids.assign(rows * sp.dim, 0);
    sp.cells.assign((sp.board_local ? covered : 1) * kOmahaCells, {0, 0});
    sp.stats.assign(rows, {1, 32768});
  }
  return OmahaAbstraction(std::move(p));
}

struct LookupResult {
  double max_ms = 0, mean_ms = 0;
};

// board_buckets on `boards` random raw boards of the street (coverage: `pick` draws a covered one).
template <class Pick>
LookupResult time_board_buckets(const OmahaAbstraction& a, Street s, int boards, std::mt19937_64& rng, Pick&& pick) {
  const int n = int(s) + 2;
  std::vector<uint32_t> out(HandSpace(a.hole_cards()).live_count(mask_of(random_cards(n, 0, rng))));
  LookupResult r;
  double sum = 0;
  for (int i = 0; i < boards; ++i) {
    const std::vector<Card> b = pick(n);
    const auto t0 = Clock::now();
    a.board_buckets(b, out);
    const double ms = secs(t0) * 1e3;
    g_sink += out[out.size() / 2];
    sum += ms;
    r.max_ms = std::max(r.max_ms, ms);
  }
  r.mean_ms = sum / boards;
  return r;
}

int run_lookup(int boards, uint64_t seed, const std::string& file) {
  std::mt19937_64 rng(seed);
  auto t0 = Clock::now();
  OmahaAbstraction a;
  if (!file.empty()) {
    ReadOptions ro;
    ro.verify = false;
    a = OmahaAbstraction::read_file(file, ro);
    std::printf("read %s in %.1f s (fingerprint %s)\n", file.c_str(), secs(t0), a.fingerprint().substr(0, 23).c_str());
    for (const Street s : kStreets)
      if (!a.all_boards(s)) {
        std::fprintf(stderr, "plo_abs_bench: --file needs a full-size abstraction (every board class)\n");
        return 2;
      }
  } else {
    std::printf("building a synthetic full-size PLO4 abstraction (tables %.2f GB)...\n",
                2.0 * double(merged_indexer(4, 3).total_classes() + merged_indexer(4, 4).total_classes() +
                             merged_indexer(4, 5).total_classes()) / 1e9);
    a = synthetic(4, nullptr, seed);
    std::printf("built in %.1f s (fingerprint %s)\n", secs(t0), a.fingerprint().substr(0, 23).c_str());
  }
  bool pass = true;
  std::printf("%-6s %12s %12s %14s %14s\n", "street", "mean ms/bd", "max ms/bd", "prepare ns", "lookup ns");
  for (const Street s : kStreets) {
    const int n = int(s) + 2;
    const LookupResult r = time_board_buckets(a, s, boards, rng, [&](int nn) { return random_cards(nn, 0, rng); });
    // Cold prepare (a fresh board each call) and a prepared lookup over random hands of one board.
    const int reps = 20000;
    std::vector<std::vector<Card>> bs(reps);
    for (auto& b : bs) b = random_cards(n, 0, rng);
    t0 = Clock::now();
    for (const auto& b : bs) g_sink += a.prepare(b).base;
    const double prep_ns = secs(t0) * 1e9 / reps;
    const OmahaBoard ob = a.prepare(bs[0]);
    std::vector<HoleCards> hands(reps);
    for (auto& h : hands) h = *make_hole_cards(random_cards(4, mask_of(bs[0]), rng));
    t0 = Clock::now();
    for (const auto& h : hands) g_sink += a.bucket(ob, h);
    const double look_ns = secs(t0) * 1e9 / reps;
    std::printf("%-6s %12.2f %12.2f %14.1f %14.1f\n", street_name(s), r.mean_ms, r.max_ms, prep_ns, look_ns);
    pass = pass && r.max_ms <= 200.0;
  }
  // ES traversal lookups: fresh deals; 3 cold prepares, every seat on each street.
  for (const int seats : {2, 6}) {
    const int deals = 200000;
    std::vector<std::vector<Card>> d(deals);
    for (auto& v : d) v = random_cards(5 + 4 * seats, 0, rng);
    t0 = Clock::now();
    std::vector<std::array<HoleCards, 6>> holes(deals);
    for (int i = 0; i < deals; ++i)
      for (int p = 0; p < seats; ++p) holes[size_t(i)][size_t(p)] = *make_hole_cards(std::span<const Card>(d[size_t(i)].data() + 5 + 4 * p, 4));
    t0 = Clock::now();
    for (int i = 0; i < deals; ++i) {
      const OmahaDeal od = a.prepare_deal(std::span<const Card>(d[size_t(i)].data(), 5));
      for (int p = 0; p < seats; ++p) {
        const auto b = a.street_buckets(od, holes[size_t(i)][size_t(p)]);
        g_sink += b[0] + b[1] + b[2];
      }
    }
    std::printf("ES traversal, %d seats (%d bucket lookups): %.0f ns\n", seats, 3 * seats, secs(t0) * 1e9 / deals);
  }
  std::printf("G1 (all-hand bucket lookup <= 200 ms per board, every street): %s\n", pass ? "PASS" : "FAIL");
  return pass ? 0 : 1;
}

int run_kernel(int k, int boards, uint32_t flop_runouts, uint64_t seed) {
  std::mt19937_64 rng(seed);
  om::RiverKernel kern(k);
  double full = 0, lean = 0;
  for (int i = 0; i < boards; ++i) {
    const auto b = random_cards(5, 0, rng);
    auto t0 = Clock::now();
    kern.run(b, true);
    full += secs(t0);
    t0 = Clock::now();
    kern.run(b, false);
    lean += secs(t0);
  }
  full /= boards;
  lean /= boards;
  om::FeatureConfig fc;
  fc.hole_cards = k;
  fc.flop_runouts = flop_runouts;
  om::BoardFeaturizer bf(fc);
  om::BoardPoints bp;
  double river = 0, turn = 0, flop = 0;
  const int tb = std::max(1, boards / 8);
  for (int i = 0; i < boards; ++i) {
    const auto t0 = Clock::now();
    bf.run(Street::kRiver, rng() % board_indexer(5).total_classes(), bp);
    river += secs(t0);
  }
  for (int i = 0; i < tb; ++i) {
    const auto t0 = Clock::now();
    bf.run(Street::kTurn, rng() % board_indexer(4).total_classes(), bp);
    turn += secs(t0);
  }
  {
    const auto t0 = Clock::now();
    bf.run(Street::kFlop, rng() % board_indexer(3).total_classes(), bp);
    flop += secs(t0);
  }
  river /= boards;
  turn /= tb;
  const uint32_t ro = flop_runouts ? flop_runouts : 1176;
  std::printf("PLO%d river kernel: full %.2f ms, lean %.2f ms per board (%zu hands)\n", k, full * 1e3, lean * 1e3,
              kern.size());
  std::printf("features per board: river %.2f ms, turn %.1f ms (48 runouts), flop %.1f ms (%u runouts)\n", river * 1e3,
              turn * 1e3, flop * 1e3, ro);
  const double hr = (river * 134459 + turn * 16432 + flop * 1755) / 3600;
  std::printf("full-size features (all boards): river %.2f + turn %.2f + flop %.2f = %.2f core-hours\n",
              river * 134459 / 3600, turn * 16432 / 3600, flop * 1755 / 3600, hr);
  return 0;
}

int run_smoke() {
  std::mt19937_64 rng(5);
  std::array<std::vector<uint64_t>, 3> lists;
  for (int s = 0; s < 3; ++s) {
    const uint64_t nb = board_indexer(s + 3).total_classes();
    for (int j = 0; j < 6; ++j) lists[size_t(s)].push_back((nb / 7) * uint64_t(j + 1) + uint64_t(s));
    std::sort(lists[size_t(s)].begin(), lists[size_t(s)].end());
  }
  const OmahaAbstraction a = synthetic(4, &lists, 9);
  int fails = 0;
  for (const Street s : kStreets) {
    const int n = int(s) + 2;
    const auto pick = [&](int) {
      const uint64_t bc = lists[size_t(slot(s))][rng() % lists[size_t(slot(s))].size()];
      return board_indexer(n).unindex(bc).canonical;
    };
    const auto b = pick(n);
    std::vector<uint32_t> out(HandSpace(4).live_count(mask_of(b)));
    a.board_buckets(b, out);
    size_t i = 0;
    HandSpace(4).for_each_live(mask_of(b), [&](HandIndex, const HoleCards& h) { fails += a.bucket(h.cards(), b) != out[i++]; });
    const LookupResult r = time_board_buckets(a, s, 3, rng, pick);
    std::printf("smoke %s: board_buckets %.2f ms per board\n", street_name(s), r.mean_ms);
  }
  run_kernel(4, 1, 8, 3);
  std::printf("smoke: %s\n", fails ? "FAIL" : "ok");
  return fails ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  int boards = 32, k = 4;
  uint64_t seed = 1;
  uint32_t flop_runouts = 0;
  bool kernel = false, smoke = false;
  std::string file;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--boards" && i + 1 < argc) boards = std::atoi(argv[++i]);
    else if (a == "--seed" && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--cards" && i + 1 < argc) k = std::atoi(argv[++i]);
    else if (a == "--flop-runouts" && i + 1 < argc) flop_runouts = uint32_t(std::atoi(argv[++i]));
    else if (a == "--kernel") kernel = true;
    else if (a == "--file" && i + 1 < argc) file = argv[++i];
    else if (a == "--smoke") smoke = true;
    else {
      std::fprintf(stderr, "plo_abs_bench: unknown option %s\n", a.c_str());
      return 2;
    }
  }
  try {
    if (smoke) return run_smoke();
    if (kernel) return run_kernel(k, boards, flop_runouts, seed);
    return run_lookup(boards, seed, file);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "plo_abs_bench: %s\n", e.what());
    return 1;
  }
}
