// clang-format off
// gsabs: the card-abstraction pipeline on the command line (docs/design/mc9.md §5).
//
// gsabs build [--preset bringup|default|b500|b2000|b5000|b10000|b20000] [--buckets F,T,R] [--iters F,T,R] [--seed S]
//             [--init-sample N] [--lloyd-sample N] [--lloyd-per-bucket N] [--threads N] [--no-hamerly]
//             [--checks F,T,R] [--out FILE | --dir DIR] [--git HASH] [--no-provenance] [--report FILE]
//     Generates an abstraction and writes it (default: <cache dir>/<fingerprint>.gsabs). Prints a JSON
//     summary (fingerprint, table hashes, timings, peak memory) on stdout. --preset is applied first, the
//     other options then override it whatever their position. --git defaults to `git describe` of the
//     source tree the tool was built from ("unknown" outside a git checkout).
// gsabs info FILE
//     The header.
// gsabs verify FILE [--golden G] [--samples N] [--no-hash]
//     Reads with full verification (section and table sha256, fingerprint), then checks bucket ids,
//     non-empty buckets, card lookups against the tables and suit-permutation invariance on random hands,
//     and the golden subset G if given.
// gsabs golden FILE --out G [--samples N]
//     Writes a golden subset of FILE.
// gsabs check-golden G [--file F | --dir DIR]
//     Verifies an abstraction against the golden subset G. --file F: the file F (exit 1 if it is absent or
//     differs). --dir DIR: the file named by G's fingerprint in DIR (exit 1 if absent; the other .gsabs
//     files there are listed with their fingerprints). Neither: the file named by G's fingerprint in the
//     default cache, exit 77 (skipped) if it has not been generated on this machine.
// gsabs lookup FILE HOLE BOARD
//     e.g. gsabs lookup f.gsabs AsKd Qh7c2s5d
// gsabs cache-dir
//     Prints the default cache directory.
// Any command: --only-if-env VAR exits 77 (skipped) unless VAR is set (opt-in CTest entries).
// clang-format on
#include <stdio.h>
#include <sys/utsname.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <map>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/build.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/thread_pool.hpp"

using namespace gs;
using namespace gs::cardabs;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr int kSkip = 77;

[[noreturn]] void usage(const std::string& msg) {
  std::cerr << "gsabs: " << msg << "\n(see tools/gsabs/main.cpp for the commands)\n";
  std::exit(2);
}

std::array<uint32_t, 3> triple(const std::string& s) {
  std::array<uint32_t, 3> v{};
  std::stringstream ss(s);
  std::string tok;
  int i = 0;
  while (std::getline(ss, tok, ',')) {
    if (i >= 3) usage("expected F,T,R: " + s);
    v[size_t(i++)] = uint32_t(std::stoul(tok));
  }
  if (i == 1)
    v[1] = v[2] = v[0];
  else if (i != 3)
    usage("expected F,T,R or one value: " + s);
  return v;
}

std::string now_utc() {
  const std::time_t t = std::time(nullptr);
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
  return buf;
}

std::string machine() {
  struct utsname u{};
  if (uname(&u) != 0) return "unknown";
  return std::string(u.sysname) + " " + u.release + " " + u.machine;  // no host name
}

// `git describe` of the source tree this tool was built from, or "unknown".
std::string source_git() {
#ifdef GS_ABS_SOURCE_DIR
  const std::string dir = GS_ABS_SOURCE_DIR;
  if (dir.find('\'') != std::string::npos) return "unknown";
  const std::string cmd = "git -C '" + dir + "' describe --always --dirty --abbrev=40 2>/dev/null";
  FILE* p = ::popen(cmd.c_str(), "r");
  if (!p) return "unknown";
  char buf[256];
  std::string out;
  while (std::fgets(buf, sizeof buf, p)) out += buf;
  const int rc = ::pclose(p);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  if (rc == 0 && !out.empty()) return out;
#endif
  return "unknown";
}

void log_line(const std::string& m) {
  static const auto t0 = std::chrono::steady_clock::now();
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::fprintf(stderr, "[%8.1f s] %s\n", s, m.c_str());
}

json summary_of(const Abstraction& a) {
  json j;
  j["fingerprint"] = a.fingerprint();
  for (const Street s : kStreets)
    j["streets"][street_name(s)] = {{"buckets", a.num_buckets(s)},
                                    {"classes", a.num_classes(s)},
                                    {"nonempty", a.nonempty_buckets(s)},
                                    {"table_sha256", a.table_sha256(s)}};
  return j;
}

// UA3: while a named preset builds into the cache folder (or --dir), its marker file says so to the app (the
// preflop setup tab's abstraction state, docs/design/ua3.md): created at the start, its time refreshed at most
// every 10 s as the build logs, removed when the build ends (also on an exception).
class BuildMarker {
 public:
  BuildMarker(const std::string& preset, const fs::path& dir) {
    if (preset.empty() || preset == "custom") return;
    path_ = build_marker_path(preset, dir);
    std::error_code ec;
    fs::create_directories(path_.parent_path(), ec);
    std::ofstream(path_) << "gsabs build --preset " << preset << "\n";
    last_ = std::chrono::steady_clock::now();
  }
  ~BuildMarker() {
    std::error_code ec;
    if (!path_.empty()) fs::remove(path_, ec);
  }
  BuildMarker(const BuildMarker&) = delete;
  BuildMarker& operator=(const BuildMarker&) = delete;
  void touch() {  // any thread (the build logs from its workers)
    if (path_.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    if (now - last_ < std::chrono::seconds(10)) return;
    last_ = now;
    std::error_code ec;
    fs::last_write_time(path_, fs::file_time_type::clock::now(), ec);
  }

 private:
  fs::path path_;
  std::mutex mu_;
  std::chrono::steady_clock::time_point last_;
};

int cmd_build(int argc, char** argv) {
  // The preset first (the last --preset wins), then every other option overrides it in any position.
  std::string preset = "bringup";
  for (int i = 0; i < argc; ++i)
    if (std::string(argv[i]) == "--preset") {
      if (i + 1 >= argc) usage("--preset needs a value");
      preset = argv[++i];
    }
  BuildConfig cfg = preset_config(preset);
  int threads = 0;
  std::string out, dir, git, report_path;
  bool provenance = true;
  for (int i = 0; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(a + " needs a value");
      return argv[++i];
    };
    if (a == "--preset") {
      ++i;  // applied above
    } else if (a == "--buckets") {
      cfg.buckets = triple(val());
      cfg.preset = "custom";
    } else if (a == "--iters") {
      cfg.max_iters = triple(val());
    } else if (a == "--seed") {
      cfg.seed = std::stoull(val());
    } else if (a == "--init-sample") {
      cfg.init_sample = std::stoull(val());
    } else if (a == "--lloyd-sample") {
      cfg.lloyd_sample = std::stoull(val());
    } else if (a == "--lloyd-per-bucket") {
      cfg.lloyd_per_bucket = uint32_t(std::stoul(val()));
    } else if (a == "--threads") {
      threads = std::stoi(val());
    } else if (a == "--no-hamerly") {
      cfg.hamerly = false;
    } else if (a == "--checks") {
      cfg.check_samples = triple(val());
    } else if (a == "--out") {
      out = val();
    } else if (a == "--dir") {
      dir = val();
    } else if (a == "--git") {
      git = val();
    } else if (a == "--no-provenance") {
      provenance = false;
    } else if (a == "--report") {
      report_path = val();
    } else {
      usage("unknown option " + a);
    }
  }
  if (!out.empty() && !dir.empty()) usage("--out and --dir exclude each other");
  if (provenance && git.empty()) git = source_git();
  ThreadPoolOptions po;
  po.num_threads = threads;
  po.qos = ThreadQos::kUtility;
  ThreadPool pool(po);
  log_line("gsabs build: preset " + cfg.preset + ", buckets " + std::to_string(cfg.buckets[0]) + "/" +
           std::to_string(cfg.buckets[1]) + "/" + std::to_string(cfg.buckets[2]) + ", seed " +
           std::to_string(cfg.seed) + ", " + std::to_string(pool.num_threads()) + " threads");
  BuildReport rep;
  BuildMarker marker(out.empty() ? cfg.preset : std::string(), dir.empty() ? fs::path() : fs::path(dir));
  Abstraction a = build_abstraction(
      cfg, &pool,
      [&marker](const std::string& m) {
        log_line(m);
        marker.touch();
      },
      &rep);
  json timings = {
      {"total_s", rep.seconds_total},
      {"river_strength_s", rep.seconds_river_strength},
      {"ochs_s", rep.seconds_ochs},
      {"river_features_s", rep.seconds_river_features},
      {"turn_features_s", rep.seconds_turn_features},
      {"flop_features_s", rep.seconds_flop_features},
      {"checks_s", rep.seconds_checks},
      {"kmeans_s",
       {{"flop", rep.seconds_kmeans[0]}, {"turn", rep.seconds_kmeans[1]}, {"river", rep.seconds_kmeans[2]}}},
      {"kmeans_init_s",
       {{"flop", rep.seconds_kmeans_init[0]},
        {"turn", rep.seconds_kmeans_init[1]},
        {"river", rep.seconds_kmeans_init[2]}}}};
  if (provenance) {
    json p = {{"tool", "gsabs build"},  {"git", git},
              {"created", now_utc()},   {"machine", machine()},
              {"threads", rep.threads}, {"peak_rss_bytes", rep.peak_rss_bytes},
              {"timings", timings}};
    a.set_provenance_json(p.dump());
  }
  const fs::path path =
      !out.empty() ? fs::path(out) : cache_path(a.fingerprint(), dir.empty() ? fs::path() : fs::path(dir));
  const auto tw = std::chrono::steady_clock::now();
  a.write_file(path);
  const double write_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - tw).count();
  json s = summary_of(a);
  s["file"] = path.string();
  s["file_bytes"] = fs::file_size(path);
  s["write_s"] = write_s;
  s["timings"] = timings;
  s["threads"] = rep.threads;
  s["peak_rss_bytes"] = rep.peak_rss_bytes;
  s["iterations"] = rep.iterations;
  s["converged"] = rep.converged;
  s["clustering"] = json::parse(a.parts().clustering_json);
  std::cout << s.dump(2) << "\n";
  if (!report_path.empty()) std::ofstream(report_path) << s.dump(2) << "\n";
  return 0;
}

int cmd_info(const std::string& file) {
  ReadOptions ro;
  ro.verify = false;
  const Abstraction a = Abstraction::read_file(file, ro);
  json h = json::parse(a.header_json());
  std::cout << h.dump(2) << "\n";
  return 0;
}

// Verification of a loaded abstraction; returns the number of failures.
int verify_loaded(const Abstraction& a, uint32_t samples) {
  int fails = 0;
  auto bad = [&](const std::string& m) {
    if (fails < 20) std::cerr << "FAIL " << m << "\n";
    ++fails;
  };
  for (const Street s : kStreets) {
    const uint32_t k = a.num_buckets(s);
    std::vector<uint64_t> count(k, 0);
    for (const uint16_t b : a.table(s)) {
      if (b >= k) {
        bad(std::string(street_name(s)) + ": bucket id out of range");
        break;
      }
      ++count[b];
    }
    const uint32_t nonempty =
        uint32_t(std::count_if(count.begin(), count.end(), [](uint64_t c) { return c != 0; }));
    if (nonempty != a.nonempty_buckets(s))
      bad(std::string(street_name(s)) + ": stats disagree with the table");
    std::cout << street_name(s) << ": " << a.num_classes(s) << " classes, " << k << " buckets, " << nonempty
              << " non-empty, smallest " << *std::min_element(count.begin(), count.end()) << ", largest "
              << *std::max_element(count.begin(), count.end()) << " classes\n";
    if (nonempty != k)
      bad(std::string(street_name(s)) + ": " + std::to_string(k - nonempty) + " empty buckets");
  }
  // Card lookups: tables vs bucket(), street_buckets(), board_buckets(); suit-permutation invariance.
  std::mt19937_64 rng(12345);
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  std::vector<uint16_t> bb(1326);
  for (uint32_t i = 0; i < samples; ++i) {
    std::array<Card, 52> deck{};
    for (int c = 0; c < 52; ++c) deck[size_t(c)] = Card(c);
    std::shuffle(deck.begin(), deck.end(), rng);
    const Hole h{deck[0], deck[1]};
    const std::array<Card, 5> board{deck[2], deck[3], deck[4], deck[5], deck[6]};
    const auto sb = a.street_buckets(h, board);
    for (int n = 3; n <= 5; ++n) {
      Card c[7] = {h.c1, h.c2};
      for (int j = 0; j < n; ++j) c[2 + j] = board[size_t(j)];
      const Street s = Street(n - 2);
      const uint64_t idx = hand_indexer(n).index(std::span<const Card>(c, size_t(n) + 2));
      if (a.bucket_of_index(s, idx) != sb[size_t(n - 3)]) bad("street_buckets vs table");
      if (a.bucket(h, std::span<const Card>(board.data(), size_t(n))) != sb[size_t(n - 3)])
        bad("bucket vs street_buckets");
    }
    std::shuffle(perm.begin(), perm.end(), rng);
    auto p = [&](Card c) { return make_card(rank_of(c), perm[size_t(suit_of(c))]); };
    const Hole ph{p(h.c1), p(h.c2)};
    const std::array<Card, 5> pb{p(board[0]), p(board[1]), p(board[2]), p(board[3]), p(board[4])};
    if (a.street_buckets(ph, pb) != sb) bad("suit permutation changes a bucket");
    if (i < 64) {
      const int n = 3 + int(i % 3);
      a.board_buckets(std::span<const Card>(board.data(), size_t(n)), bb);
      int combo = 0;
      for (int x = 0; x < 52; ++x)
        for (int y = x + 1; y < 52; ++y, ++combo) {
          const Hole hh{Card(x), Card(y)};
          bool clash = false;
          for (int j = 0; j < n; ++j) clash |= board[size_t(j)] == Card(x) || board[size_t(j)] == Card(y);
          const uint16_t want =
              clash ? kNoBucket : a.bucket(hh, std::span<const Card>(board.data(), size_t(n)));
          if (bb[size_t(combo)] != want) bad("board_buckets");
        }
    }
  }
  std::cout << "lookups: " << samples
            << " random hands (tables, street_buckets, suit permutations), 64 boards\n";
  return fails;
}

struct Golden {
  std::string fingerprint;
  std::map<std::string, std::string> sha;
  std::map<std::string, uint32_t> buckets, nonempty;
  std::map<std::string, uint64_t> classes;
  std::vector<std::tuple<std::string, uint64_t, uint16_t>> entries;
};

Golden read_golden(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot open " + path);
  Golden g;
  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ss(line);
    std::string kind;
    ss >> kind;
    if (kind == "fingerprint") {
      ss >> g.fingerprint;
    } else if (kind == "table") {
      std::string st, sha;
      uint32_t k;
      uint64_t n;
      uint32_t ne;
      ss >> st >> k >> n >> ne >> sha;
      g.buckets[st] = k;
      g.classes[st] = n;
      g.nonempty[st] = ne;
      g.sha[st] = sha;
    } else if (kind == "entry") {
      std::string st;
      uint64_t idx;
      unsigned b;
      ss >> st >> idx >> b;
      g.entries.emplace_back(st, idx, uint16_t(b));
    }
  }
  if (g.fingerprint.empty()) throw std::runtime_error(path + ": no fingerprint line");
  return g;
}

int check_against_golden(const Abstraction& a, const Golden& g) {
  int fails = 0;
  auto bad = [&](const std::string& m) {
    if (fails < 20) std::cerr << "FAIL golden: " << m << "\n";
    ++fails;
  };
  if (a.fingerprint() != g.fingerprint) bad("fingerprint " + a.fingerprint() + " vs " + g.fingerprint);
  for (const Street s : kStreets) {
    const std::string nm = street_name(s);
    if (g.sha.count(nm) == 0) {
      bad("no table line for " + nm);
      continue;
    }
    if (a.table_sha256(s) != g.sha.at(nm)) bad(nm + " table sha256");
    if (a.num_buckets(s) != g.buckets.at(nm) || a.num_classes(s) != g.classes.at(nm) ||
        a.nonempty_buckets(s) != g.nonempty.at(nm))
      bad(nm + " counts");
  }
  for (const auto& [st, idx, b] : g.entries) {
    Street s = st == "flop" ? Street::kFlop : st == "turn" ? Street::kTurn : Street::kRiver;
    if (idx >= a.num_classes(s) || a.bucket_of_index(s, idx) != b) bad(st + " entry " + std::to_string(idx));
  }
  std::cout << "golden: fingerprint, 3 table hashes and " << g.entries.size() << " entries "
            << (fails ? "DIFFER" : "match") << "\n";
  return fails;
}

int cmd_verify(int argc, char** argv) {
  if (argc < 1) usage("verify FILE");
  const std::string file = argv[0];
  std::string golden;
  uint32_t samples = 20000;
  ReadOptions ro;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--golden" && i + 1 < argc)
      golden = argv[++i];
    else if (a == "--samples" && i + 1 < argc)
      samples = uint32_t(std::stoul(argv[++i]));
    else if (a == "--no-hash")
      ro.verify = false;
    else
      usage("unknown option " + a);
  }
  const auto t0 = std::chrono::steady_clock::now();
  const Abstraction a = Abstraction::read_file(file, ro);
  const double load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::cout << "read " << file << " in " << load_s << " s ("
            << (ro.verify ? "sha256 verified" : "no hash check") << "), peak RSS "
            << peak_rss_bytes() / (1 << 20) << " MiB\nfingerprint " << a.fingerprint() << "\n";
  int fails = verify_loaded(a, samples);
  if (!golden.empty()) fails += check_against_golden(a, read_golden(golden));
  std::cout << (fails ? "FAILED" : "OK") << "\n";
  return fails ? 1 : 0;
}

int cmd_golden(int argc, char** argv) {
  if (argc < 1) usage("golden FILE --out G");
  const std::string file = argv[0];
  std::string out;
  uint32_t samples = 200;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--out" && i + 1 < argc)
      out = argv[++i];
    else if (a == "--samples" && i + 1 < argc)
      samples = uint32_t(std::stoul(argv[++i]));
    else
      usage("unknown option " + a);
  }
  if (out.empty()) usage("golden needs --out");
  const Abstraction a = Abstraction::read_file(file);
  const json cl = json::parse(a.parts().clustering_json);
  std::ofstream f(out);
  f << "# gs.abs/1 golden subset (tools/gsabs golden; docs/design/mc9.md §5). Preset "
    << cl.value("preset", "?") << ", seed " << cl.value("seed", "?") << ".\n";
  f << "# The full file is not in the repository: regenerate it with gsabs build --preset "
    << cl.value("preset", "?") << " (any thread count) and check it with gsabs check-golden.\n";
  f << "fingerprint " << a.fingerprint() << "\n";
  for (const Street s : kStreets)
    f << "table " << street_name(s) << " " << a.num_buckets(s) << " " << a.num_classes(s) << " "
      << a.nonempty_buckets(s) << " " << a.table_sha256(s) << "\n";
  for (const Street s : kStreets)
    for (uint32_t i = 0; i < samples; ++i) {
      const uint64_t idx = counter_random(0x474f4c44, uint64_t(s), i) % a.num_classes(s);
      f << "entry " << street_name(s) << " " << idx << " " << a.bucket_of_index(s, idx) << "\n";
    }
  std::cout << "wrote " << out << "\n";
  return 0;
}

int cmd_check_golden(int argc, char** argv) {
  if (argc < 1) usage("check-golden G [--file F | --dir DIR]");
  const Golden g = read_golden(argv[0]);
  fs::path dir, file;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--dir" && i + 1 < argc)
      dir = argv[++i];
    else if (a == "--file" && i + 1 < argc)
      file = argv[++i];
    else
      usage("unknown option " + a);
  }
  if (!dir.empty() && !file.empty()) usage("check-golden: --file and --dir exclude each other");
  const fs::path p = !file.empty() ? file : cache_path(g.fingerprint, dir);
  if (!fs::exists(p)) {
    if (file.empty() && dir.empty()) {
      std::cout << "skipped: " << p.string() << " is not cached (generate it with gsabs build)\n";
      return kSkip;
    }
    // An explicit file or directory is expected to hold the abstraction: its absence is a failure, and a
    // regenerated file under another fingerprint is the likely cause.
    std::cout << "FAIL: " << p.string() << " does not exist\n";
    const fs::path d = !dir.empty() ? dir : p.parent_path();
    std::error_code ec;
    if (fs::is_directory(d, ec))
      for (const auto& e : fs::directory_iterator(d, ec)) {
        if (e.path().extension() != kFileExtension) continue;
        try {
          ReadOptions ro;
          ro.verify = false;
          ro.require_full_size = false;
          std::cout << "  " << e.path().filename().string() << ": fingerprint "
                    << Abstraction::read_file(e.path(), ro).fingerprint() << "\n";
        } catch (const std::exception& x) {
          std::cout << "  " << e.path().filename().string() << ": unreadable (" << x.what() << ")\n";
        }
      }
    std::cout << "golden fingerprint " << g.fingerprint << "\nFAILED\n";
    return 1;
  }
  const Abstraction a = Abstraction::read_file(p);
  int fails = verify_loaded(a, 2000);
  fails += check_against_golden(a, g);
  std::cout << (fails ? "FAILED" : "OK") << "\n";
  return fails ? 1 : 0;
}

int cmd_lookup(int argc, char** argv) {
  if (argc != 3) usage("lookup FILE HOLE BOARD");
  ReadOptions ro;
  ro.verify = false;
  const Abstraction a = Abstraction::read_file(argv[0], ro);
  const auto hole = parse_cards(argv[1]);
  const auto board = parse_cards(argv[2]);
  if (!hole || hole->size() != 2 || !board || board->size() < 3 || board->size() > 5) usage("bad cards");
  const Hole h{(*hole)[0], (*hole)[1]};
  for (size_t n = 3; n <= board->size(); ++n) {
    const Street s = Street(n - 2);
    const uint16_t b = a.bucket(h, std::span<const Card>(board->data(), n));
    std::cout << street_name(s) << " bucket " << b << " (mean equity " << a.mean_equity(s, b) << ")\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  // --only-if-env VAR (any command): exit 77 (skipped) unless VAR is set and not "0" (opt-in CTest entries).
  std::vector<char*> args;
  for (int i = 0; i < argc; ++i) {
    if (std::string(argv[i]) == "--only-if-env" && i + 1 < argc) {
      const char* v = std::getenv(argv[++i]);
      if (!v || !*v || std::string(v) == "0") {
        std::cout << "skipped: " << argv[i] << " is not set\n";
        return kSkip;
      }
      continue;
    }
    args.push_back(argv[i]);
  }
  argc = int(args.size());
  argv = args.data();
  if (argc < 2) usage("missing command");
  const std::string cmd = argv[1];
  try {
    if (cmd == "build") return cmd_build(argc - 2, argv + 2);
    if (cmd == "info" && argc == 3) return cmd_info(argv[2]);
    if (cmd == "verify") return cmd_verify(argc - 2, argv + 2);
    if (cmd == "golden") return cmd_golden(argc - 2, argv + 2);
    if (cmd == "check-golden") return cmd_check_golden(argc - 2, argv + 2);
    if (cmd == "lookup") return cmd_lookup(argc - 2, argv + 2);
    if (cmd == "cache-dir") {
      std::cout << default_cache_dir().string() << "\n";
      return 0;
    }
  } catch (const std::exception& e) {
    std::cerr << "gsabs: " << e.what() << "\n";
    return 1;
  }
  usage("unknown command " + cmd);
}
