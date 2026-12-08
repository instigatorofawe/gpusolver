// gs_equity_tables: generate, check and cross-check the exact equity tables (docs/design/mc2t.md).
//
//   gs_equity_tables generate  [--dir D] [--threads N] [--tables hu|threeway|all] [--board-limit K]
//   gs_equity_tables check     [--dir D] [--hu-class F]
//   gs_equity_tables portfolio [--generated P] [--dir D]   P = <portfolio>/pushfold/shared/src/generated
//   gs_equity_tables ompeval   [--dir D] [--hu all|N] [--threeway N] [--e2 N] [--seed S] [--threads N]
//   gs_equity_tables golden-write --out F [--dir D] [--count N] [--seed S]
//   gs_equity_tables golden-check --golden F [--dir D]
//
// D defaults to the cache directory (gs::equity::default_cache_dir()). `generate` writes the table files
// there and prints their sha256; `check` verifies the files against the expected hashes and runs the
// consistency checks; `portfolio` compares class-level data with the portfolio lookups' generated Rust
// tables; `ompeval` recomputes entries by brute force with OMPEval's EquityCalculator (exact integer
// comparison of win / tie counts); the golden subset is the committed sample tests/data/equity/golden.txt.
//
// `portfolio` without --generated takes $GPUSOLVER_PORTFOLIO_DIR/pushfold/shared/src/generated and exits 77
// (CTest: skipped) when that is unset. Any command with `--only-if-env NAME` exits 77 unless $NAME is set
// and not empty (the opt-in full-table tests, mc2t.md §6).
#include <omp/CardRange.h>
#include <omp/EquityCalculator.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/equity/generate.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/thread_pool.hpp"

namespace fs = std::filesystem;
using namespace gs;
using namespace gs::equity;

namespace {

struct Args {
  std::string cmd;
  std::map<std::string, std::string> opt;
  std::string get(const std::string& k, const std::string& d = "") const {
    auto it = opt.find(k);
    return it == opt.end() ? d : it->second;
  }
};

Args parse(int argc, char** argv) {
  Args a;
  if (argc > 1) a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    std::string k = argv[i];
    if (k.rfind("--", 0) != 0) throw std::runtime_error("unexpected argument " + k);
    k = k.substr(2);
    if (i + 1 >= argc) throw std::runtime_error("--" + k + " needs a value");
    a.opt[k] = argv[++i];
  }
  return a;
}

fs::path dir_of(const Args& a) { return a.opt.count("dir") ? fs::path(a.get("dir")) : default_cache_dir(); }
fs::path file_of(const Args& a, TableKind k) { return dir_of(a) / table_file_name(k); }

ThreadPoolOptions pool_opts(const Args& a) {
  ThreadPoolOptions o;
  o.num_threads = std::atoi(a.get("threads", "0").c_str());
  o.spin_ns = 0;
  return o;
}

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Prints a table file's size and hash; false if the manifest has a hash for it and the file differs.
bool print_file(const fs::path& p, TableKind k) {
  const std::string h = sha256_file(p);
  const std::string_view want = expected_sha256(k);
  std::printf("  %-16s %10ju bytes  sha256 %s  %s\n", std::string(table_file_name(k)).c_str(),
              uintmax_t(fs::file_size(p)), h.c_str(),
              want.empty() ? "(no expected hash yet)"
              : h == want  ? "matches the manifest"
                           : "DIFFERS FROM THE MANIFEST");
  return want.empty() || h == want;
}

int report(const char* what, const std::vector<std::string>& f) {
  if (f.empty()) {
    std::printf("%s: all checks pass\n", what);
    return 0;
  }
  std::printf("%s: %zu failure(s)\n", what, f.size());
  for (const std::string& s : f) std::printf("  %s\n", s.c_str());
  return 1;
}

// ---------------------------------------------------------------------------------------------------------

int cmd_generate(const Args& a) {
  const std::string which = a.get("tables", "all");
  const uint64_t limit = std::strtoull(a.get("board-limit", "0").c_str(), nullptr, 10);
  ThreadPool pool(pool_opts(a));
  const fs::path dir = dir_of(a);
  int rc = 0;
  std::printf("threads %d, directory %s\n", pool.num_threads(), dir.string().c_str());
  double last = 0;
  auto progress = [&](uint64_t d, uint64_t n) {
    const double t = now_s();
    if (t - last < 10 && d != n) return;
    last = t;
    std::fprintf(stderr, "  %" PRIu64 " / %" PRIu64 " boards\n", d, n);
  };
  if (which == "hu" || which == "all") {
    HuTables t = generate_hu(&pool, progress);
    std::printf("heads-up sweep: %" PRIu64 " canonical boards (weight %" PRIu64
                "), %.2f s (board loop %.2f s), %d threads\n",
                t.stats.boards, t.stats.board_weight, t.stats.seconds, t.stats.board_seconds,
                t.stats.threads);
    if (report("heads-up checks", t.stats.failures)) {
      std::printf("heads-up tables not written\n");
      return 1;
    }
    write_table(dir / table_file_name(TableKind::kHuClass), t.cls);
    write_table(dir / table_file_name(TableKind::kHuCombo), t.combo);
    if (!print_file(dir / table_file_name(TableKind::kHuClass), TableKind::kHuClass)) rc = 1;
    if (!print_file(dir / table_file_name(TableKind::kHuCombo), TableKind::kHuCombo)) rc = 1;
  }
  if (which == "threeway" || which == "all") {
    ThreewayTables t = generate_threeway(&pool, progress, limit);
    std::printf("three-way generator: %" PRIu64 " canonical boards (weight %" PRIu64
                "), %.2f s (board loop %.2f s), %d threads\n",
                t.stats.boards, t.stats.board_weight, t.stats.seconds, t.stats.board_seconds,
                t.stats.threads);
    if (limit > 0) {
      std::printf("board limit %" PRIu64
                  ": partial tables, not written; board loop extrapolated to all boards %.1f s\n",
                  limit, t.stats.board_seconds * 134459.0 / double(limit));
      return rc;
    }
    if (report("three-way generator self-checks", t.stats.failures)) {
      std::printf("three-way tables not written\n");
      return 1;
    }
    write_table(dir / table_file_name(TableKind::kThreeway), t.shares);
    write_table(dir / table_file_name(TableKind::kDeadClass), t.dead);
    if (!print_file(dir / table_file_name(TableKind::kThreeway), TableKind::kThreeway)) rc = 1;
    if (!print_file(dir / table_file_name(TableKind::kDeadClass), TableKind::kDeadClass)) rc = 1;
  }
  return rc;
}

int cmd_check(const Args& a) {
  int rc = 0;
  const fs::path hu_path =
      a.opt.count("hu-class") ? fs::path(a.get("hu-class")) : file_of(a, TableKind::kHuClass);
  std::printf("files:\n");
  if (!print_file(hu_path, TableKind::kHuClass)) rc = 1;
  for (TableKind k : {TableKind::kHuCombo, TableKind::kThreeway, TableKind::kDeadClass})
    if (fs::exists(file_of(a, k)) && !print_file(file_of(a, k), k)) rc = 1;
  const HuClassTable hu = read_hu_class(hu_path);
  if (fs::exists(file_of(a, TableKind::kHuCombo)))
    rc |= report("heads-up tables", check_hu_tables(hu, read_hu_combo(file_of(a, TableKind::kHuCombo))));
  if (fs::exists(file_of(a, TableKind::kThreeway)) && fs::exists(file_of(a, TableKind::kDeadClass))) {
    const double t0 = now_s();
    double lote = 0;
    rc |= report("three-way tables",
                 check_threeway_tables(read_threeway(file_of(a, TableKind::kThreeway)),
                                       read_dead_class(file_of(a, TableKind::kDeadClass)), hu, 20, &lote));
    std::printf(
        "  E2 law of total expectation: exact in integers; f64 max |sum_k n E2 / sum_k n - E_HU| = %.3e "
        "(%.1f s)\n",
        lote, now_s() - t0);
  }
  return rc;
}

// ---------------------------------------------------------------------------------------------------------
// Portfolio comparison (class-level data only)

std::vector<uint64_t> read_rust_array(const fs::path& p) {
  std::ifstream in(p);
  if (!in) throw std::runtime_error("cannot open " + p.string());
  std::stringstream ss;
  ss << in.rdbuf();
  const std::string s = ss.str();
  const size_t start = s.find("= [");
  if (start == std::string::npos) throw std::runtime_error("no array in " + p.string());
  std::vector<uint64_t> v;
  uint64_t cur = 0;
  bool in_num = false;
  for (size_t i = start + 3; i < s.size(); ++i) {
    const char c = s[i];
    if (std::isdigit(static_cast<unsigned char>(c))) {
      cur = cur * 10 + uint64_t(c - '0');
      in_num = true;
    } else {
      if (in_num) v.push_back(cur);
      cur = 0;
      in_num = false;
      if (c == ';') break;
    }
  }
  return v;
}

// The portfolio clone's checked-out commit, if `root` is a git checkout with a detached HEAD or a branch ref
// file (empty otherwise, e.g. for a `git archive` copy).
std::string portfolio_commit(const fs::path& root) {
  auto first_line = [](const fs::path& p) {
    std::ifstream in(p);
    std::string line;
    std::getline(in, line);
    return line;
  };
  const std::string head = first_line(root / ".git" / "HEAD");
  if (head.rfind("ref: ", 0) == 0) return first_line(root / ".git" / head.substr(5));
  return head;
}

int cmd_portfolio(const Args& a) {
  fs::path g = a.get("generated");
  if (g.empty()) {
    const char* e = std::getenv("GPUSOLVER_PORTFOLIO_DIR");
    if (!e || !*e) {
      std::printf("portfolio comparison skipped: neither --generated nor GPUSOLVER_PORTFOLIO_DIR given\n");
      return 77;
    }
    const fs::path root(e);
    const std::string commit = portfolio_commit(root);
    std::printf("portfolio clone %s, commit %s%s\n", root.string().c_str(),
                commit.empty() ? "unknown (no .git)" : commit.c_str(),
                commit.empty() || commit.rfind("e5e558b", 0) == 0
                    ? ""
                    : " (NOT the pinned e5e558b: the tolerances of mc2t.md §4 are for that commit)");
    g = root / "pushfold" / "shared" / "src" / "generated";
  }
  int rc = 0;
  constexpr double kQ = 65535.0;
  // Heads-up: u16 equity, strict upper triangle, seat i; u8 deal counts, upper triangle with the diagonal.
  const HuClassTable hu =
      read_hu_class(a.opt.count("hu-class") ? fs::path(a.get("hu-class")) : file_of(a, TableKind::kHuClass));
  const std::vector<uint64_t> pe = read_rust_array(g / "headsup" / "headsup_equity.rs");
  const std::vector<uint64_t> pm = read_rust_array(g / "headsup" / "headsup_matchup.rs");
  if (pe.size() != kClassPairsStrict || pm.size() != kClassPairs)
    throw std::runtime_error("unexpected heads-up sizes");
  double worst = 0;
  int worst_i = 0, worst_j = 0;
  size_t over = 0, deal_diff = 0;
  uint64_t deal_sum = 0;
  for (int i = 0; i < kClasses; ++i)
    for (int j = i; j < kClasses; ++j) {
      if (pm[pair_index(i, j)] != hu.deals[pair_index(i, j)]) ++deal_diff;
      deal_sum += pm[pair_index(i, j)] * (i == j ? 1 : 2);
      if (i == j) continue;
      const double d = std::fabs(hu.equity(i, j) - double(pe[pair_index_strict(i, j)]) / kQ);
      if (d > 7.7e-6) ++over;
      if (d > worst) {
        worst = d;
        worst_i = i;
        worst_j = j;
      }
    }
  std::printf("heads-up equity: %u pairs, max |ours - u16/65535| = %.3e (%s vs %s), above 7.7e-6: %zu\n",
              kClassPairsStrict, worst, hand_class_name(worst_i).c_str(), hand_class_name(worst_j).c_str(),
              over);
  std::printf("heads-up deals: %zu of %u differ; portfolio full-matrix sum %" PRIu64 "\n", deal_diff,
              kClassPairs, deal_sum);
  if (over || deal_diff || deal_sum != kHuOrderedDeals) rc = 1;

  // Three-way: [u16; 2] shares in colex_triple order (third = remainder), u16 deals per seating.
  if (fs::exists(file_of(a, TableKind::kThreeway))) {
    const ThreewayTable t = read_threeway(file_of(a, TableKind::kThreeway));
    const std::vector<uint64_t> qe = read_rust_array(g / "threeway" / "threeway_equity.rs");
    const std::vector<uint64_t> qm = read_rust_array(g / "threeway" / "threeway_matchup.rs");
    if (qe.size() != 2 * size_t(kClassTriples) || qm.size() != kClassTriples)
      throw std::runtime_error("unexpected three-way sizes");
    double w01 = 0, w2 = 0;
    uint32_t w01_idx = 0, w2_idx = 0;
    size_t o01 = 0, o2 = 0, ddiff = 0, possible = 0;
    uint64_t ordered = 0;
    for (uint32_t idx = 0; idx < kClassTriples; ++idx) {
      const std::array<int, 3> c = colex_triple(idx);
      ordered += qm[idx] * num_orderings(c);
      if (qm[idx] != t.deals[idx]) ++ddiff;
      if (t.deals[idx] == 0) {
        if (qe[2 * idx] != 0 || qe[2 * idx + 1] != 0) ++o01;
        continue;
      }
      ++possible;
      const double q0 = double(qe[2 * idx]) / kQ, q1 = double(qe[2 * idx + 1]) / kQ;
      for (int p = 0; p < 2; ++p) {
        const double d = std::fabs(t.shares[idx][size_t(p)] - (p == 0 ? q0 : q1));
        if (d > 7.7e-6) ++o01;
        if (d > w01) {
          w01 = d;
          w01_idx = idx;
        }
      }
      const double d2 = std::fabs(t.shares[idx][2] - (1.0 - q0 - q1));
      if (d2 > 1.6e-5) ++o2;
      if (d2 > w2) {
        w2 = d2;
        w2_idx = idx;
      }
    }
    auto name = [](uint32_t idx) {
      const std::array<int, 3> c = colex_triple(idx);
      return hand_class_name(c[0]) + " " + hand_class_name(c[1]) + " " + hand_class_name(c[2]);
    };
    std::printf(
        "three-way shares: %zu possible slots; stored shares max diff %.3e (%s), above 7.7e-6: %zu; "
        "remainder max diff %.3e (%s), above 1.6e-5: %zu\n",
        possible, w01, name(w01_idx).c_str(), o01, w2, name(w2_idx).c_str(), o2);
    std::printf("three-way deals: %zu of %u differ; portfolio sum over seatings %" PRIu64 "\n", ddiff,
                kClassTriples, ordered);
    if (o01 || o2 || ddiff || ordered != kThreewayOrderedDeals) rc = 1;
  } else {
    std::printf("three-way: %s missing, skipped\n", file_of(a, TableKind::kThreeway).string().c_str());
  }
  std::printf("portfolio comparison: %s\n", rc ? "FAILED" : "pass");
  return rc;
}

// ---------------------------------------------------------------------------------------------------------
// OMPEval brute force: exact integer win / tie counts

struct OmpCounts {
  uint64_t hands = 0;
  std::array<uint64_t, 3> twelfths{};  // 12 x pot share per player, summed over hands
};

OmpCounts omp_run(const std::vector<int>& classes, uint64_t dead) {
  std::vector<omp::CardRange> ranges;
  for (int c : classes) ranges.emplace_back(hand_class_name(c));
  omp::EquityCalculator eq;
  OmpCounts out;
  if (!eq.start(ranges, 0, dead, true, 0, nullptr, 1e9, 1)) return out;
  eq.wait();
  const omp::EquityCalculator::Results r = eq.getResults();
  out.hands = r.hands;
  for (unsigned m = 1; m < (1u << classes.size()); ++m) {
    const int k = __builtin_popcount(m);
    for (size_t p = 0; p < classes.size(); ++p)
      if (m & (1u << p)) out.twelfths[p] += r.winsByPlayerMask[m] * uint64_t(12 / k);
  }
  return out;
}

template <class F>
void parallel(int threads, size_t n, F&& f) {
  std::atomic<size_t> next{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < std::max(1, threads); ++t)
    ts.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < n;) f(i);
    });
  for (auto& t : ts) t.join();
}

int cmd_ompeval(const Args& a) {
  int threads = std::atoi(a.get("threads", "0").c_str());
  if (threads <= 0) threads = default_thread_count();
  std::mt19937_64 rng(std::strtoull(a.get("seed", "20261207").c_str(), nullptr, 10));
  int rc = 0;
  std::mutex mu;

  // Heads-up: every pair (--hu all) or a sample.
  const std::string hu_opt = a.get("hu", "200");
  const HuClassTable hu =
      read_hu_class(a.opt.count("hu-class") ? fs::path(a.get("hu-class")) : file_of(a, TableKind::kHuClass));
  std::vector<std::pair<int, int>> pairs;
  for (int i = 0; i < kClasses; ++i)
    for (int j = i; j < kClasses; ++j) pairs.emplace_back(i, j);
  if (hu_opt != "all") {
    std::shuffle(pairs.begin(), pairs.end(), rng);
    pairs.resize(std::min(pairs.size(), size_t(std::atoi(hu_opt.c_str()))));
  }
  double t0 = now_s();
  size_t bad = 0;
  parallel(threads, pairs.size(), [&](size_t k) {
    const auto [i, j] = pairs[k];
    const OmpCounts o = omp_run({i, j}, 0);
    const uint32_t p = pair_index(i, j);
    // 12 x share = 6 x half-points.
    const bool ok =
        o.hands == uint64_t(hu.deals[p]) * kBoardsHu && o.twelfths[0] == 6 * uint64_t(hu.half_points[p]);
    if (!ok) {
      std::lock_guard<std::mutex> g(mu);
      if (bad++ < 10)
        std::printf("  HU MISMATCH %s vs %s: OMPEval hands %" PRIu64 " 12x %" PRIu64 ", ours %" PRIu64
                    " %" PRIu64 "\n",
                    hand_class_name(i).c_str(), hand_class_name(j).c_str(), o.hands, o.twelfths[0],
                    uint64_t(hu.deals[p]) * kBoardsHu, 6 * uint64_t(hu.half_points[p]));
    }
  });
  std::printf(
      "OMPEval heads-up: %zu class pairs (i <= j), exact counts equal: %zu, mismatches %zu (%.1f s)\n",
      pairs.size(), pairs.size() - bad, bad, now_s() - t0);
  if (bad) rc = 1;

  // Three-way: sampled slots (plus fixed edge cases), exact integer share numerators.
  const size_t n3 = size_t(std::atoi(a.get("threeway", "100").c_str()));
  if (n3 > 0 && fs::exists(file_of(a, TableKind::kThreeway))) {
    const ThreewayTable t = read_threeway(file_of(a, TableKind::kThreeway));
    std::vector<uint32_t> slots = {
        colex_index(0, 14, 28), colex_index(1, 1, 1),    colex_index(168, 168, 168), colex_index(0, 1, 1),
        colex_index(0, 0, 14),  colex_index(13, 13, 13), colex_index(12, 25, 168),   colex_index(0, 0, 1)};
    std::uniform_int_distribution<uint32_t> d(0, kClassTriples - 1);
    while (slots.size() < n3 + 8) slots.push_back(d(rng));
    t0 = now_s();
    bad = 0;
    size_t impossible = 0;
    parallel(threads, slots.size(), [&](size_t k) {
      const uint32_t idx = slots[k];
      const std::array<int, 3> c = colex_triple(idx);
      const OmpCounts o = omp_run({c[0], c[1], c[2]}, 0);
      const uint64_t n = t.deals[idx];
      bool ok = o.hands == n * kBoardsThreeway;
      for (int p = 0; p < 3 && ok && n > 0; ++p) {
        const double ours = t.shares[idx][size_t(p)] * 12.0 * double(n) * double(kBoardsThreeway);
        ok = uint64_t(std::nearbyint(ours)) == o.twelfths[size_t(p)];
      }
      std::lock_guard<std::mutex> g(mu);
      if (n == 0) ++impossible;
      if (!ok && bad++ < 10)
        std::printf("  3-WAY MISMATCH slot %u (%s %s %s): OMPEval hands %" PRIu64 " (%" PRIu64 " %" PRIu64
                    " %" PRIu64 "), ours deals %" PRIu64 "\n",
                    idx, hand_class_name(c[0]).c_str(), hand_class_name(c[1]).c_str(),
                    hand_class_name(c[2]).c_str(), o.hands, o.twelfths[0], o.twelfths[1], o.twelfths[2], n);
    });
    std::printf(
        "OMPEval three-way: %zu slots (%zu impossible), exact counts equal: %zu, mismatches %zu (%.1f s)\n",
        slots.size(), impossible, slots.size() - bad, bad, now_s() - t0);
    if (bad) rc = 1;
  }

  // E2[i,j|k]: per combo of k, OMPEval heads-up with that combo dead; summed.
  const size_t ne = size_t(std::atoi(a.get("e2", "50").c_str()));
  if (ne > 0 && fs::exists(file_of(a, TableKind::kDeadClass)) &&
      fs::exists(file_of(a, TableKind::kThreeway))) {
    const DeadClassTable dt = read_dead_class(file_of(a, TableKind::kDeadClass));
    const ThreewayTable t = read_threeway(file_of(a, TableKind::kThreeway));
    std::vector<std::array<int, 3>> trip = {{{12, 168, 25}}, {{0, 1, 13}}, {{0, 13, 1}}, {{1, 14, 0}}};
    std::uniform_int_distribution<int> d(0, kClasses - 1);
    while (trip.size() < ne + 4) {
      int i = d(rng), j = d(rng), k = d(rng);
      if (i == j) continue;
      if (i > j) std::swap(i, j);
      trip.push_back({i, j, k});
    }
    t0 = now_s();
    bad = 0;
    parallel(threads, trip.size(), [&](size_t q) {
      const auto [i, j, k] = trip[q];
      std::array<int, 12> combos{};
      const int nk = hand_class_combos(k, combos);
      uint64_t hands = 0, tw = 0;
      for (int m = 0; m < nk; ++m) {
        const OmpCounts o = omp_run({i, j}, combo_mask(combos[size_t(m)]));
        hands += o.hands;
        tw += o.twelfths[0];
      }
      const uint64_t n = t.deals[colex_index(i, j, k)];
      const double ours = dt.e2[size_t(pair_index_strict(i, j)) * kClasses + size_t(k)] * 2.0 * double(n) *
                          double(kBoardsThreeway);
      const bool ok = hands == n * kBoardsThreeway && (n == 0 || 6 * uint64_t(std::nearbyint(ours)) == tw);
      std::lock_guard<std::mutex> g(mu);
      if (!ok && bad++ < 10)
        std::printf("  E2 MISMATCH %s vs %s | %s: OMPEval hands %" PRIu64 " 12x %" PRIu64
                    ", ours deals %" PRIu64 " half-points %.1f\n",
                    hand_class_name(i).c_str(), hand_class_name(j).c_str(), hand_class_name(k).c_str(), hands,
                    tw, n, ours);
    });
    std::printf("OMPEval E2: %zu entries, exact counts equal: %zu, mismatches %zu (%.1f s)\n", trip.size(),
                trip.size() - bad, bad, now_s() - t0);
    if (bad) rc = 1;
  }
  return rc;
}

// ---------------------------------------------------------------------------------------------------------
// Golden subset: a committed sample of the large tables (tests check it against OMPEval and, when the
// cache holds the full tables, against them).

int cmd_golden_write(const Args& a) {
  const size_t count = size_t(std::atoi(a.get("count", "1000").c_str()));
  const uint64_t seed = std::strtoull(a.get("seed", "20261207").c_str(), nullptr, 10);
  std::mt19937_64 rng(seed);
  const ThreewayTable t = read_threeway(file_of(a, TableKind::kThreeway));
  const DeadClassTable d = read_dead_class(file_of(a, TableKind::kDeadClass));
  const HuComboTable hc = read_hu_combo(file_of(a, TableKind::kHuCombo));
  std::ofstream out(a.get("out"));
  if (!out) throw std::runtime_error("cannot write " + a.get("out"));
  out << "# gs_equity golden subset v1 (docs/design/mc2t.md section 5): seed " << seed << ", " << count
      << " entries per table, written by gs_equity_tables golden-write\n";
  out << "# threeway <slot> <deals> <share0> <share1> <share2> | e2 <i> <j> <k> <E2> | hu_combo <x> <y> "
         "<half_points>\n";
  char buf[256];
  std::set<uint32_t> ss;
  std::uniform_int_distribution<uint32_t> ds(0, kClassTriples - 1);
  while (ss.size() < count) ss.insert(ds(rng));
  for (uint32_t idx : ss) {
    std::snprintf(buf, sizeof buf, "threeway %u %u %.17g %.17g %.17g\n", idx, unsigned(t.deals[idx]),
                  t.shares[idx][0], t.shares[idx][1], t.shares[idx][2]);
    out << buf;
  }
  std::set<uint64_t> es;
  std::uniform_int_distribution<uint64_t> de(0, kDeadClassEntries - 1);
  while (es.size() < count) es.insert(de(rng));
  for (uint64_t e : es) {
    const uint32_t p = uint32_t(e / kClasses);
    const int k = int(e % kClasses);
    int i = 0;
    while (pair_index_strict(i, kClasses - 1) < p) ++i;
    const int j = int(p - pair_index_strict(i, i + 1)) + i + 1;
    std::snprintf(buf, sizeof buf, "e2 %d %d %d %.17g\n", i, j, k, d.e2[e]);
    out << buf;
  }
  std::set<std::pair<int, int>> cs;
  std::uniform_int_distribution<int> dc(0, kNumCombos - 1);
  while (cs.size() < count) {
    int x = dc(rng), y = dc(rng);
    if (x == y || (combo_mask(x) & combo_mask(y))) continue;
    if (x > y) std::swap(x, y);
    cs.insert({x, y});
  }
  for (auto [x, y] : cs) {
    std::snprintf(buf, sizeof buf, "hu_combo %d %d %u\n", x, y, hc.half_points[combo_pair_index(x, y)]);
    out << buf;
  }
  std::printf("wrote %s\n", a.get("out").c_str());
  return 0;
}

int cmd_golden_check(const Args& a) {
  std::ifstream in(a.get("golden"));
  if (!in) throw std::runtime_error("cannot open " + a.get("golden"));
  const bool has3 = fs::exists(file_of(a, TableKind::kThreeway)),
             hasd = fs::exists(file_of(a, TableKind::kDeadClass)),
             hasc = fs::exists(file_of(a, TableKind::kHuCombo));
  ThreewayTable t;
  DeadClassTable d;
  HuComboTable hc;
  if (has3) t = read_threeway(file_of(a, TableKind::kThreeway));
  if (hasd) d = read_dead_class(file_of(a, TableKind::kDeadClass));
  if (hasc) hc = read_hu_combo(file_of(a, TableKind::kHuCombo));
  size_t n = 0, bad = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ls(line);
    std::string kind;
    ls >> kind;
    if (kind == "threeway" && has3) {
      uint32_t idx, deals;
      double s[3];
      ls >> idx >> deals >> s[0] >> s[1] >> s[2];
      ++n;
      if (t.deals[idx] != deals || t.shares[idx][0] != s[0] || t.shares[idx][1] != s[1] ||
          t.shares[idx][2] != s[2])
        ++bad;
    } else if (kind == "e2" && hasd) {
      int i, j, k;
      double e;
      ls >> i >> j >> k >> e;
      ++n;
      if (d.e2[size_t(pair_index_strict(i, j)) * kClasses + size_t(k)] != e) ++bad;
    } else if (kind == "hu_combo" && hasc) {
      int x, y;
      uint32_t h;
      ls >> x >> y >> h;
      ++n;
      if (hc.half_points[combo_pair_index(x, y)] != h) ++bad;
    }
  }
  std::printf("golden subset: %zu entries compared, %zu differ\n", n, bad);
  return bad ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.opt.count("only-if-env")) {
      const char* e = std::getenv(a.get("only-if-env").c_str());
      if (!e || !*e) {
        std::printf("skipped: %s is not set\n", a.get("only-if-env").c_str());
        return 77;
      }
    }
    if (a.cmd == "generate") return cmd_generate(a);
    if (a.cmd == "check") return cmd_check(a);
    if (a.cmd == "portfolio") return cmd_portfolio(a);
    if (a.cmd == "ompeval") return cmd_ompeval(a);
    if (a.cmd == "golden-write") return cmd_golden_write(a);
    if (a.cmd == "golden-check") return cmd_golden_check(a);
    std::fprintf(
        stderr,
        "usage: gs_equity_tables generate|check|portfolio|ompeval|golden-write|golden-check [--options]\n"
        "(docs/design/mc2t.md; the header of tools/equity_tables/main.cpp lists the options)\n");
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "gs_equity_tables: %s\n", e.what());
    return 1;
  }
}
