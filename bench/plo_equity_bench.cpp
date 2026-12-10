// plo_equity_bench (docs/design/pl2.md §5, §6): PL2's throughput report, the long PV0 equity check, and the
// generator of top-% rankings (plo4_eq_v1 came from it; a new ranking needs a new name).
//
//   plo_equity_bench [--threads T] [--seed S]
//       Throughput: exact hand-vs-hand equity (boards per second, preflop and flop), Monte Carlo (samples per
//       second: hand vs hand, hand vs range, range vs range, hand vs random), range parsing and evaluation (ms
//       per expression over all 270,725 PLO4 hands), per-board categories (ms per board, all hands). One thread
//       and T threads where it applies. plo_scope.md sets no gate for these; this is a report.
//   plo_equity_bench --check [--matchups 20] [--threads 6] [--seed 1]
//       PV0 (plo_scope.md §6): N random preflop PLO4 matchups (1,086,008 boards each) plus random flop / turn
//       deals, exact_equity against the independent oracle (tests/omaha_oracle.hpp, its own enumeration), every
//       count equal, and eq(a vs b) + eq(b vs a) = 1. Exit 1 on a mismatch.
//   plo_equity_bench --ranking OUT.cpp --name NAME [--samples 60000] [--threads 6] [--seed 20261209]
//       Writes a new ranking NAME to OUT.cpp: the 16,432 PLO4 preflop classes ordered by Monte Carlo equity
//       against one random hand (each class's representative, its own seed), best first, ties by class id.
//       NAME must be new ([a-z][a-z0-9_]*, not plo4_eq_v1 or another ranking of this build: names enter spot
//       keys through the range text, so a name never changes its order) and OUT.cpp must not exist. The file
//       defines gs::detail::ranking_NAME::{kOrder, kCount, kSamples, kSeed}; registering it is a manual step
//       (plo_ranking.cpp's rankings() and gs_poker's sources).
//   plo_equity_bench --smoke
//       A few seconds of each mode (CTest).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_equity.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "omaha_oracle.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace gs;

double secs(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

struct Args {
  bool check = false, smoke = false;
  std::string ranking, name;
  int matchups = 20, threads = 6;
  uint64_t samples = 60000, seed = 1;
  bool seed_given = false;
};

HoleCards hole(const char* t) { return *parse_hole_cards(t); }

std::vector<Card> deal(std::mt19937_64& rng, int n, CardMask& used) {
  std::vector<Card> out;
  while (int(out.size()) < n) {
    const Card c = Card(rng() % 52);
    if (has_card(used, c)) continue;
    used |= card_bit(c);
    out.push_back(c);
  }
  return out;
}

WeightedHands range_of(const char* expr) {
  WeightedHands w;
  PloRangeExpr::parse(expr, 4).for_each([&](HandIndex, const HoleCards& h, float x) {
    w.hands.push_back(h);
    w.weights.push_back(x);
  });
  return w;
}

// ---- Throughput ----

int run_bench(const Args& a) {
  const int T = a.threads;
  const bool smoke = a.smoke;
  std::printf("plo_equity_bench: threads %d%s\n", T, smoke ? " (smoke)" : "");
  // Exact, preflop.
  const std::vector<HoleCards> hu = {hole("AsAhKsKh"), hole("9c8d7c6d")};
  for (int t : {1, T}) {
    if (smoke && t > 1) break;
    const auto t0 = Clock::now();
    const ExactEquity e = exact_equity(Variant::kPlo4, hu, smoke ? std::vector<Card>{parse_card("2c").value()} :
                                                                   std::vector<Card>{}, t);
    const double s = secs(t0);
    std::printf("exact HU %s, %d thread(s): %llu boards in %.3f s = %.2f M boards/s (equity %.6f)\n",
                smoke ? "one dead card" : "preflop", t, (unsigned long long)e.boards, s, e.boards / s / 1e6, e.equity(0));
  }
  // Exact, random flops (one thread).
  {
    std::mt19937_64 rng(a.seed);
    uint64_t boards = 0;
    const int flops = smoke ? 20 : 400;
    const auto t0 = Clock::now();
    for (int i = 0; i < flops; ++i) {
      CardMask used = 0;
      const auto h1 = deal(rng, 4, used), h2 = deal(rng, 4, used), b = deal(rng, 3, used);
      const std::vector<HoleCards> hs = {*make_hole_cards(h1), *make_hole_cards(h2)};
      boards += exact_equity(Variant::kPlo4, hs, b, 1).boards;
    }
    const double s = secs(t0);
    std::printf("exact HU flop, 1 thread: %d flops, %llu boards in %.3f s = %.3f ms per flop, %.2f M boards/s\n",
                flops, (unsigned long long)boards, s, 1e3 * s / flops, boards / s / 1e6);
  }
  // Monte Carlo.
  const uint64_t n = smoke ? 50000 : 2000000;
  const auto mc_row = [&](const char* what, const std::vector<WeightedHands>& pl, const std::vector<Card>& board) {
    for (int t : {1, T}) {
      if (smoke && t > 1) break;
      const auto t0 = Clock::now();
      const McEquity m = mc_equity(Variant::kPlo4, pl, board, n, a.seed, t);
      const double s = secs(t0);
      std::printf("MC %-34s %d thread(s): %llu samples (%llu deals) in %.3f s = %.2f M samples/s, eq %.5f +- %.5f\n",
                  what, t, (unsigned long long)m.samples, (unsigned long long)m.attempts, s, m.samples / s / 1e6,
                  m.equity[0], m.se[0]);
    }
  };
  const WeightedHands aakk{{hole("AsAhKsKh")}, {1.0}}, rund{{hole("9c8d7c6d")}, {1.0}};
  mc_row("hand vs hand, preflop", {aakk, rund}, {});
  mc_row("hand vs random, preflop", {aakk, WeightedHands{}}, {});
  const auto t_range = Clock::now();
  const WeightedHands r15 = range_of(default_plo_ranking(4) ? "15%" : "AA,KK,QQ,JT98");
  const WeightedHands r2 = range_of("$ds:[A-T][A-T][A-T][A-T],RR$ss");
  std::printf("ranges for MC built in %.3f s (%zu and %zu hands)\n", secs(t_range), r15.hands.size(), r2.hands.size());
  mc_row(default_plo_ranking(4) ? "hand vs 15%, preflop" : "hand vs AA,KK,QQ,JT98", {aakk, r15}, {});
  mc_row("range vs range, flop Ks9h4c", {r15, r2}, *parse_cards("Ks9h4c"));
  // Range parsing and evaluation over all PLO4 hands.
  {
    std::vector<float> w(270725);
    for (const char* expr : {"AA**", "AA**!AAA*:$ds", "$ds!AA**:KK**", "(AA,KK,QQ)@50,[A-T][A-T][A-T][A-T]:$ds",
                             "RROO,AxKx**,$0g:$ds", "15%"}) {
      if (std::strcmp(expr, "15%") == 0 && !default_plo_ranking(4)) continue;
      const auto t0 = Clock::now();
      const PloRangeExpr e = PloRangeExpr::parse(expr, 4);
      const double tp = secs(t0);
      const auto t1 = Clock::now();
      const PloRangeStats st = e.evaluate(w);
      std::printf("range %-40s parse %.3f ms, evaluate %.2f ms, %llu hands\n", expr, 1e3 * tp, 1e3 * secs(t1),
                  (unsigned long long)st.hands);
    }
  }
  // Per-board categories, every PLO4 hand.
  {
    std::vector<PloHandCategory> out(270725);
    const HandSpace sp(4);
    for (const char* b : {"Kh7d2c", "Kh7d2cTs", "Kh7d2cTs9s"}) {
      const auto cards = *parse_cards(b);
      const int reps = smoke ? 1 : 10;
      double build = 0, all = 0;
      for (int r = 0; r < reps; ++r) {
        const auto t0 = Clock::now();
        const OmahaBoardClassifier cls(cards);
        build += secs(t0);
        const auto t1 = Clock::now();
        cls.classify_all(sp, out);
        all += secs(t1);
      }
      std::printf("categories %-10s build %.3f ms, classify_all %.2f ms (%.1f ns per hand)\n", b, 1e3 * build / reps,
                  1e3 * all / reps, 1e9 * all / reps / 270725);
    }
  }
  return 0;
}

// ---- PV0 check against the oracle ----

uint32_t oracle_key(const HoleCards& h, const std::array<Card, 5>& b) { return gs::test::oracle_omaha_key(h.cards(), b); }

// The oracle's equity of two hands: its own enumeration (recursive over card values), shares in halves.
std::array<uint64_t, 3> oracle_hu(const HoleCards& x, const HoleCards& y, const std::vector<Card>& board) {
  std::array<uint64_t, 3> r{};  // boards, share x (halves), share y (halves)
  const CardMask used = mask_of(board) | x.mask() | y.mask();
  std::array<Card, 5> b{};
  for (size_t i = 0; i < board.size(); ++i) b[i] = board[i];
  const auto rec = [&](auto&& self, size_t pos, int from) -> void {
    if (pos == 5) {
      const uint32_t kx = oracle_key(x, b), ky = oracle_key(y, b);
      r[1] += kx > ky ? 2 : kx == ky ? 1 : 0;
      r[2] += ky > kx ? 2 : kx == ky ? 1 : 0;
      ++r[0];
      return;
    }
    for (int c = from; c < 52; ++c) {
      if (has_card(used, Card(c))) continue;
      b[pos] = Card(c);
      self(self, pos + 1, c + 1);
    }
  };
  rec(rec, board.size(), 0);
  return r;
}

int run_check(const Args& a) {
  std::mt19937_64 rng(a.seed);
  struct Job {
    HoleCards x, y;
    std::vector<Card> board;
  };
  std::vector<Job> jobs;
  for (int i = 0; i < a.matchups; ++i) {
    CardMask used = 0;
    const auto h1 = deal(rng, 4, used), h2 = deal(rng, 4, used);
    jobs.push_back({*make_hole_cards(h1), *make_hole_cards(h2), {}});
  }
  for (int i = 0; i < 50 * std::max(1, a.matchups); ++i) {
    CardMask used = 0;
    const auto h1 = deal(rng, 4, used), h2 = deal(rng, 4, used), b = deal(rng, 3 + i % 2, used);
    jobs.push_back({*make_hole_cards(h1), *make_hole_cards(h2), b});
  }
  std::atomic<size_t> next{0};
  std::atomic<int> bad{0};
  std::atomic<uint64_t> boards{0};
  const auto t0 = Clock::now();
  std::vector<std::thread> pool;
  for (int t = 0; t < a.threads; ++t)
    pool.emplace_back([&] {
      for (size_t j; (j = next.fetch_add(1)) < jobs.size();) {
        const Job& jb = jobs[j];
        const ExactEquity e = exact_equity(Variant::kPlo4, std::vector<HoleCards>{jb.x, jb.y}, jb.board, 1);
        const ExactEquity f = exact_equity(Variant::kPlo4, std::vector<HoleCards>{jb.y, jb.x}, jb.board, 1);
        const auto o = oracle_hu(jb.x, jb.y, jb.board);
        const bool ok = e.boards == o[0] && e.share[0] == o[1] && e.share[1] == o[2] && e.denominator == 2 * o[0] &&
                        e.share[0] + f.share[0] == e.denominator;
        boards += e.boards;
        if (!ok && bad.fetch_add(1) < 10)
          std::printf("MISMATCH %s vs %s, %zu board cards\n", hole_cards_string(jb.x).c_str(),
                      hole_cards_string(jb.y).c_str(), jb.board.size());
      }
    });
  for (auto& th : pool) th.join();
  std::printf("PV0 equity check: %zu matchups (%d preflop), %llu boards, %d mismatches, %.1f s, %d threads: %s\n",
              jobs.size(), a.matchups, (unsigned long long)boards.load(), bad.load(), secs(t0), a.threads,
              bad ? "FAIL" : "PASS");
  return bad ? 1 : 0;
}

// ---- Ranking generator ----

// The refusals of --ranking, before any work: a missing, malformed or existing name, an existing output file.
// Returns an error message, empty if the run may go ahead.
std::string ranking_refusal(const Args& a) {
  if (a.name.empty()) return "--ranking needs --name NAME (a new ranking name, e.g. plo4_eq_v2)";
  bool ok = a.name.size() <= 40 && a.name[0] >= 'a' && a.name[0] <= 'z';
  for (char c : a.name) ok = ok && ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_');
  if (!ok) return "--name " + a.name + ": expected [a-z][a-z0-9_]*, at most 40 characters";
  if (a.name == "plo4_eq_v1" || find_plo_ranking(a.name))
    return "--name " + a.name + ": that ranking exists; a regenerated order needs a new name";
  if (std::FILE* f = std::fopen(a.ranking.c_str(), "r")) {
    std::fclose(f);
    return a.ranking + " exists; will not overwrite it (write a new file)";
  }
  return "";
}

int run_ranking(const Args& a) {
  if (const std::string why = ranking_refusal(a); !why.empty()) {
    std::fprintf(stderr, "plo_equity_bench: %s\n", why.c_str());
    return 2;
  }
  const RoundIndexer& ix = turn_unordered_indexer();  // RoundIndexer({4}): the PLO4 preflop class ids
  const uint32_t classes = uint32_t(ix.total_classes());
  std::vector<double> eq(classes), se(classes);
  std::vector<HoleCards> rep(classes);
  for (uint32_t c = 0; c < classes; ++c) {
    rep[c] = *make_hole_cards(ix.unindex(c).canonical);
    if (preflop_class(rep[c]) != c) {
      std::fprintf(stderr, "class %u: representative maps to %u\n", c, preflop_class(rep[c]));
      return 1;
    }
  }
  std::atomic<uint32_t> next{0};
  const auto t0 = Clock::now();
  std::vector<std::thread> pool;
  for (int t = 0; t < a.threads; ++t)
    pool.emplace_back([&] {
      for (uint32_t c; (c = next.fetch_add(1)) < classes;) {
        const std::vector<WeightedHands> pl = {WeightedHands{{rep[c]}, {1.0}}, WeightedHands{}};
        const McEquity m = mc_equity(Variant::kPlo4, pl, {}, a.samples, a.seed * 0x9E3779B97F4A7C15ull + c, 1);
        eq[c] = m.equity[0];
        se[c] = m.se[0];
        if (c % 2000 == 0) std::fprintf(stderr, "  class %u / %u (%.0f s)\n", c, classes, secs(t0));
      }
    });
  for (auto& th : pool) th.join();
  std::vector<uint32_t> order(classes);
  std::iota(order.begin(), order.end(), 0u);
  std::stable_sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return eq[x] > eq[y]; });
  // "x": create only, so a file that appeared during the run is not replaced either.
  std::FILE* f = std::fopen(a.ranking.c_str(), "wx");
  if (!f) {
    std::perror(a.ranking.c_str());
    return 1;
  }
  const char* nm = a.name.c_str();
  std::fprintf(f,
               "// Generated by `plo_equity_bench --ranking` (docs/design/pl2.md §3); do not edit. %s: the 16,432 PLO4\n"
               "// preflop classes (RoundIndexer({4}) ids), best first, by Monte Carlo equity against one random hand\n"
               "// (%llu deals per class, seed %llu; ties by class id). Best: %s %.4f; worst: %s %.4f.\n"
               "// Register it in plo_ranking.cpp's rankings() and add this file to gs_poker's sources.\n"
               "#include <cstddef>\n#include <cstdint>\n\nnamespace gs::detail::ranking_%s {\n"
               "extern const uint16_t kOrder[];\nextern const size_t kCount;\n"
               "extern const uint64_t kSamples;\nextern const uint64_t kSeed;\n"
               "const uint16_t kOrder[] = {\n",
               nm, (unsigned long long)a.samples, (unsigned long long)a.seed, hole_cards_string(rep[order.front()]).c_str(),
               eq[order.front()], hole_cards_string(rep[order.back()]).c_str(), eq[order.back()], nm);
  for (uint32_t i = 0; i < classes; ++i)
    std::fprintf(f, "%s%u,%s", i % 16 == 0 ? "    " : "", order[i], i % 16 == 15 || i + 1 == classes ? "\n" : " ");
  std::fprintf(f,
               "};\nconst size_t kCount = %u;\nconst uint64_t kSamples = %llu;\n"
               "const uint64_t kSeed = %llu;\n}  // namespace gs::detail::ranking_%s\n",
               classes, (unsigned long long)a.samples, (unsigned long long)a.seed, nm);
  std::fclose(f);
  double max_se = 0;
  for (double s : se) max_se = std::max(max_se, s);
  std::printf("ranking: %u classes x %llu deals in %.1f s on %d threads; largest SE %.5f\n", classes,
              (unsigned long long)a.samples, secs(t0), a.threads, max_se);
  for (int i = 0; i < 10; ++i)
    std::printf("  #%d %s %.4f +- %.4f\n", i + 1, hole_cards_string(rep[order[size_t(i)]]).c_str(), eq[order[size_t(i)]],
                se[order[size_t(i)]]);
  std::printf("  ...\n  #%u %s %.4f\n", classes, hole_cards_string(rep[order.back()]).c_str(), eq[order.back()]);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const auto val = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", name);
        std::exit(2);
      }
      return argv[++i];
    };
    if (!std::strcmp(argv[i], "--check")) a.check = true;
    else if (!std::strcmp(argv[i], "--smoke")) a.smoke = true;
    else if (!std::strcmp(argv[i], "--ranking")) a.ranking = val("--ranking");
    else if (!std::strcmp(argv[i], "--name")) a.name = val("--name");
    else if (!std::strcmp(argv[i], "--matchups")) a.matchups = std::atoi(val("--matchups"));
    else if (!std::strcmp(argv[i], "--threads")) a.threads = std::max(1, std::atoi(val("--threads")));
    else if (!std::strcmp(argv[i], "--samples")) a.samples = std::strtoull(val("--samples"), nullptr, 10);
    else if (!std::strcmp(argv[i], "--seed")) {
      a.seed = std::strtoull(val("--seed"), nullptr, 10);
      a.seed_given = true;
    } else {
      std::fprintf(stderr,
                   "usage: plo_equity_bench [--check [--matchups N] | --ranking OUT.cpp --name NAME [--samples N] | "
                   "--smoke] [--threads T] [--seed S]\n");
      return 2;
    }
  }
  if (!a.ranking.empty()) {
    if (!a.seed_given) a.seed = 20261209;
    return run_ranking(a);
  }
  if (a.check) return run_check(a);
  if (a.smoke) {
    const int rc = run_bench(a);
    Args c = a;  // the check without preflop matchups: 50 flop / turn deals against the oracle
    c.matchups = 0;
    c.threads = 2;
    return rc | run_check(c);
  }
  return run_bench(a);
}
