// clang-format off
// gsabs plo-*: the Omaha card abstraction on the command line (PLO package PL9, docs/design/pl9.md §7).
//
// gsabs plo-build [--preset plo4-v1|plo4-bringup|plo4-flop] [--cards K] [--flops F1,F2,...] [--buckets F,T,R]
//                 [--iters N] [--seed S] [--init-sample N] [--fit-per-bucket N] [--flop-runouts R]
//                 [--boards FLOP;TURN;RIVER] [--checks F,T,R] [--threads N] [--out FILE | --dir DIR]
//                 [--git HASH] [--no-provenance]
//     Builds an Omaha abstraction (default: every board, hours at full size; --flops: one or more flops and every
//     turn and river reachable from them) and writes <dir>/<fingerprint>.gsabs (default dir: the cache). Prints a
//     JSON summary. --boards takes three comma-separated board-class lists separated by ';' (tests).
//     PLO5 (--cards 5) needs --flops or --boards (a full-size PLO5 build is refused).
// gsabs plo-info FILE
//     The header (read alone: no table is decoded).
// gsabs plo-verify FILE [--samples N] [--feature-boards N] [--no-hash]
//     Reads with every hash check, then: random lookups on covered boards against the table entry of the
//     from-scratch merged id (MergedIndexer::index), bucket ranges, suit-permutation invariance, board_buckets =
//     per-hand lookups, dense ids; and per street N covered boards (default 2; all if N >= the coverage) with
//     their features recomputed: every table entry must be the nearest centre in its class's cell (PLO4 seconds
//     per board: river 0.01, turn 0.2, flop about 5.6 with all runouts).
// gsabs plo-lookup FILE HAND BOARD
//     e.g. gsabs plo-lookup f.gsabs AsKsQh2d Qd7c2s5d9h  (the board's streets that the file covers; reads the
//     whole file: 2.6 GB for a full-size PLO4 one)
// clang-format on
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/thread_pool.hpp"

using namespace gs;
using namespace gs::cardabs;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

[[noreturn]] void plo_usage(const std::string& msg) {
  std::cerr << "gsabs: " << msg << "\n(see tools/gsabs/plo.cpp for the plo-* commands)\n";
  std::exit(2);
}

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string tok;
  while (std::getline(ss, tok, sep)) out.push_back(tok);
  return out;
}

std::vector<Card> cards_of(const std::string& text) {
  std::vector<Card> out;
  for (size_t i = 0; i + 1 < text.size(); i += 2) {
    const auto c = parse_card(text.substr(i, 2));
    if (!c) plo_usage("bad card in " + text);
    out.push_back(*c);
  }
  if (text.size() % 2) plo_usage("bad cards " + text);
  return out;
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

json summary_of(const OmahaAbstraction& a) {
  json j;
  j["fingerprint"] = a.fingerprint();
  j["hole_cards"] = a.hole_cards();
  for (const Street s : kStreets)
    j["streets"][street_name(s)] = {{"buckets", a.num_buckets(s)},
                                    {"board_local", a.board_local(s)},
                                    {"classes", a.num_classes(s)},
                                    {"boards", a.covered_boards(s)},
                                    {"nonempty", a.nonempty_buckets(s)},
                                    {"table_sha256", a.table_sha256(s)}};
  return j;
}

int cmd_plo_build(int argc, char** argv) {
  OmahaBuildConfig cfg = omaha_preset_config("plo4-v1");
  for (int i = 0; i + 1 < argc; ++i)
    if (std::string(argv[i]) == "--preset") cfg = omaha_preset_config(argv[i + 1]);
  int threads = 0;
  fs::path out, dir;
  std::string git;
  bool provenance = true;
  auto num = [&](int& i) -> std::string {
    if (i + 1 >= argc) plo_usage(std::string("missing value for ") + argv[i]);
    return argv[++i];
  };
  auto triple = [&](const std::string& s) {
    const auto v = split(s, ',');
    if (v.size() != 3) plo_usage("expected F,T,R: " + s);
    return std::array<uint32_t, 3>{uint32_t(std::stoul(v[0])), uint32_t(std::stoul(v[1])), uint32_t(std::stoul(v[2]))};
  };
  for (int i = 0; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--preset") ++i;
    else if (a == "--cards") cfg.hole_cards = std::stoi(num(i));
    else if (a == "--flops") {
      for (const auto& f : split(num(i), ',')) {
        const auto c = cards_of(f);
        if (c.size() != 3) plo_usage("a flop is 3 cards: " + f);
        cfg.flops.push_back({c[0], c[1], c[2]});
      }
    } else if (a == "--buckets") {
      const auto v = triple(num(i));
      cfg.flop_buckets = v[0];
      cfg.turn_buckets = v[1];
      cfg.river_buckets = v[2];
    } else if (a == "--iters") cfg.max_iters = uint32_t(std::stoul(num(i)));
    else if (a == "--seed") cfg.seed = std::stoull(num(i));
    else if (a == "--init-sample") cfg.init_sample = std::stoull(num(i));
    else if (a == "--fit-per-bucket") cfg.fit_per_bucket = uint32_t(std::stoul(num(i)));
    else if (a == "--flop-runouts") cfg.flop_runouts = uint32_t(std::stoul(num(i)));
    else if (a == "--checks") cfg.check_samples = triple(num(i));
    else if (a == "--boards") {
      const auto parts = split(num(i), ';');
      if (parts.size() != 3) plo_usage("--boards FLOP;TURN;RIVER");
      for (size_t s = 0; s < 3; ++s)
        for (const auto& b : split(parts[s], ',')) cfg.boards[s].push_back(std::stoull(b));
    } else if (a == "--threads") threads = std::stoi(num(i));
    else if (a == "--out") out = num(i);
    else if (a == "--dir") dir = num(i);
    else if (a == "--git") git = num(i);
    else if (a == "--no-provenance") provenance = false;
    else plo_usage("unknown option " + a);
  }
  if (cfg.preset == "plo4-flop" && cfg.flops.empty()) plo_usage("plo4-flop needs --flops");
  ThreadPoolOptions po;
  po.num_threads = threads;
  ThreadPool pool(po);
  OmahaBuildReport rep;
  OmahaAbstraction a = build_omaha_abstraction(cfg, &pool, log_line, &rep);
  json timings;
  for (const Street s : kStreets) {
    const auto& r = rep.streets[size_t(slot(s))];
    timings[street_name(s)] = {{"features_s", r.seconds_features}, {"kmeans_s", r.seconds_kmeans},
                               {"assign_s", r.seconds_assign},     {"boards", r.boards},
                               {"classes", r.classes},             {"fit_boards", r.fit_boards},
                               {"fit_classes", r.fit_classes},     {"buckets_used", r.buckets_used}};
  }
  timings["checks_s"] = rep.seconds_checks;
  timings["total_s"] = rep.seconds_total;
  if (provenance) {
    json p = {{"tool", "gsabs plo-build"},
              {"git", git.empty() ? source_git() : git},
              {"created", now_utc()},
              {"machine", machine()},
              {"threads", rep.threads},
              {"peak_rss_bytes", rep.peak_rss_bytes},
              {"timings", timings}};
    a.set_provenance_json(p.dump());
  }
  const fs::path file = !out.empty() ? out : (dir.empty() ? default_cache_dir() : dir) / a.file_name();
  a.write_file(file);
  json j = summary_of(a);
  j["file"] = file.string();
  j["file_bytes"] = fs::file_size(file);
  j["timings"] = timings;
  j["peak_rss_bytes"] = rep.peak_rss_bytes;
  j["threads"] = rep.threads;
  std::cout << j.dump(2) << "\n";
  return 0;
}

int cmd_plo_info(const std::string& file) {
  std::cout << json::parse(OmahaAbstraction::read_header_json(file)).dump(2) << "\n";
  return 0;
}

// A random hand of K cards disjoint from `dead`.
HoleCards random_hand(int k, CardMask dead, std::mt19937_64& rng) {
  std::array<Card, 6> c{};
  int got = 0;
  while (got < k) {
    const Card x = Card(rng() % kNumCards);
    if ((dead >> x) & 1) continue;
    dead |= CardMask{1} << x;
    c[size_t(got++)] = x;
  }
  return *make_hole_cards(std::span<const Card>(c.data(), size_t(k)));
}

int cmd_plo_verify(int argc, char** argv) {
  if (argc < 1) plo_usage("plo-verify FILE");
  ReadOptions ro;
  uint32_t samples = 2000, feature_boards = 2;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--no-hash") ro.verify = false;
    else if (a == "--samples" && i + 1 < argc) samples = uint32_t(std::stoul(argv[++i]));
    else if (a == "--feature-boards" && i + 1 < argc) feature_boards = uint32_t(std::stoul(argv[++i]));
    else plo_usage("unknown option " + a);
  }
  const auto t0 = std::chrono::steady_clock::now();
  const OmahaAbstraction a = OmahaAbstraction::read_file(argv[0], ro);
  const double read_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  int fails = 0;
  auto bad = [&](const std::string& m) {
    if (fails < 20) std::cerr << "FAIL " << m << "\n";
    ++fails;
  };
  const int k = a.hole_cards();
  std::mt19937_64 rng(20261211);
  // First table entry of the board at coverage position `pos` (class `bc`).
  std::array<std::vector<uint64_t>, 3> prefix;
  auto table_start = [&](Street s, uint64_t pos, uint64_t bc) -> uint64_t {
    const MergedIndexer& mi = merged_indexer(k, int(s) + 2);
    if (a.all_boards(s)) return mi.board_offset(bc);
    auto& pre = prefix[size_t(slot(s))];
    if (pre.empty()) {
      const auto& cov = a.parts().streets[size_t(slot(s))].coverage;
      pre.assign(cov.size() + 1, 0);
      for (size_t i = 0; i < cov.size(); ++i) pre[i + 1] = pre[i] + mi.classes_on_board(cov[i]);
    }
    return pre[pos];
  };
  json streets;
  for (const Street s : kStreets) {
    const int n = int(s) + 2;
    const MergedIndexer& mi = merged_indexer(k, n);
    const RoundIndexer& bi = board_indexer(n);
    const uint64_t covered = a.covered_boards(s);
    uint32_t checked = 0;
    for (uint32_t j = 0; j < samples; ++j) {
      const uint64_t pos = rng() % covered;
      const uint64_t bc = a.all_boards(s) ? pos : a.parts().streets[size_t(slot(s))].coverage[pos];
      CanonicalResult cb = bi.unindex(bc);
      // A random suit permutation of the canonical board (the lookup canonicalizes it again).
      std::array<uint8_t, 4> perm{0, 1, 2, 3};
      std::shuffle(perm.begin(), perm.end(), rng);
      std::vector<Card> board(cb.canonical.size());
      CardMask bm = 0;
      for (size_t i = 0; i < board.size(); ++i) {
        board[i] = make_card(rank_of(cb.canonical[i]), perm[size_t(suit_of(cb.canonical[i]))]);
        bm |= CardMask{1} << board[i];
      }
      const HoleCards h = random_hand(k, bm, rng);
      const uint32_t got = a.bucket(h.cards(), board);
      // The table entry of the from-scratch merged id (not the prepared board's local()), and the bucket id
      // that entry stands for.
      const uint64_t id = mi.index(h.cards(), board);
      if (id < mi.board_offset(bc) || id >= mi.board_offset(bc + 1))
        bad(std::string(street_name(s)) + ": merged id outside its board");
      const uint64_t entry = table_start(s, pos, bc) + (id - mi.board_offset(bc));
      const auto& tab = a.parts().streets[size_t(slot(s))].table;
      const uint32_t want = entry < tab.size()
                                ? (a.board_local(s) ? uint32_t(bc) * a.buckets_per_board(s) : 0u) + tab[size_t(entry)]
                                : ~0u;
      if (got != want) bad(std::string(street_name(s)) + ": lookup differs from the table entry of the merged id");
      if (got >= a.num_buckets(s)) bad(std::string(street_name(s)) + ": bucket out of range");
      const uint32_t dense = a.dense_bucket(s, got);
      if (dense >= a.num_dense_buckets(s) || a.dense_bucket(a.prepare(board), h) != dense)
        bad(std::string(street_name(s)) + ": dense id");
      // Suit permutation of hand and board together.
      std::shuffle(perm.begin(), perm.end(), rng);
      std::vector<Card> pb(board.size()), ph(static_cast<size_t>(k));
      for (size_t i = 0; i < board.size(); ++i) pb[i] = make_card(rank_of(board[i]), perm[size_t(suit_of(board[i]))]);
      for (int i = 0; i < k; ++i) ph[size_t(i)] = make_card(rank_of(h.c[size_t(i)]), perm[size_t(suit_of(h.c[size_t(i)]))]);
      if (a.bucket(ph, pb) != got) bad(std::string(street_name(s)) + ": not suit-permutation invariant");
      ++checked;
    }
    // board_buckets on a few boards.
    for (int j = 0; j < 3; ++j) {
      const uint64_t pos = rng() % covered;
      const uint64_t bc = a.all_boards(s) ? pos : a.parts().streets[size_t(slot(s))].coverage[pos];
      const CanonicalResult cb = bi.unindex(bc);
      CardMask bm = 0;
      for (const Card c : cb.canonical) bm |= CardMask{1} << c;
      const HandSpace space(k);
      std::vector<uint32_t> all(space.live_count(bm));
      a.board_buckets(cb.canonical, all);
      const OmahaBoard ob = a.prepare(cb.canonical);
      size_t i = 0;
      space.for_each_live(bm, [&](HandIndex, const HoleCards& h) {
        if (a.bucket(ob, h) != all[i++]) bad(std::string(street_name(s)) + ": board_buckets differs");
      });
    }
    // The table against recomputed features (distinct seeded boards; all of them if few).
    std::vector<uint64_t> fpos;
    if (feature_boards >= covered) {
      for (uint64_t p = 0; p < covered; ++p) fpos.push_back(p);
    } else {
      while (fpos.size() < feature_boards) {
        const uint64_t p = rng() % covered;
        if (std::find(fpos.begin(), fpos.end(), p) == fpos.end()) fpos.push_back(p);
      }
      std::sort(fpos.begin(), fpos.end());
    }
    uint64_t fclasses = 0, fmis = 0;
    const auto tf = std::chrono::steady_clock::now();
    auto since = [](auto t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); };
    for (const uint64_t p : fpos) {
      const uint64_t bc = a.all_boards(s) ? p : a.parts().streets[size_t(slot(s))].coverage[p];
      const OmahaAssignmentCheck c = omaha_check_assignment(a, s, bc);
      fclasses += c.classes;
      fmis += c.mismatches;
      if (c.mismatches)
        bad(std::string(street_name(s)) + ": board class " + std::to_string(bc) + ": " +
            std::to_string(c.mismatches) + " table entries are not the nearest centre of the recomputed features");
    }
    streets[street_name(s)] = {{"lookups", checked},
                               {"nonempty", a.nonempty_buckets(s)},
                               {"buckets", a.num_buckets(s)},
                               {"dense_buckets", a.num_dense_buckets(s)},
                               {"boards", covered},
                               {"feature_boards", fpos.size()},
                               {"feature_classes", fclasses},
                               {"feature_mismatches", fmis},
                               {"feature_s", since(tf)}};
  }
  json j = summary_of(a);
  j["read_s"] = read_s;
  j["verified_hashes"] = ro.verify;
  j["checks"] = streets;
  j["failures"] = fails;
  std::cout << j.dump(2) << "\n";
  return fails ? 1 : 0;
}

int cmd_plo_lookup(int argc, char** argv) {
  if (argc != 3) plo_usage("plo-lookup FILE HAND BOARD");
  ReadOptions ro;
  ro.verify = false;
  const OmahaAbstraction a = OmahaAbstraction::read_file(argv[0], ro);
  const auto hole = cards_of(argv[1]);
  const auto board = cards_of(argv[2]);
  if (board.size() < 3 || board.size() > 5) plo_usage("board of 3 to 5 cards");
  json j;
  for (size_t n = 3; n <= board.size(); ++n) {
    const std::span<const Card> b(board.data(), n);
    const Street s = Street(n - 2);
    if (!a.covers(b)) {
      j[street_name(s)] = "not covered";
      continue;
    }
    const uint32_t bucket = a.bucket(hole, b);
    j[street_name(s)] = {{"bucket", bucket}, {"mean_equity", a.mean_equity(s, bucket)}};
  }
  std::cout << j.dump(2) << "\n";
  return 0;
}

}  // namespace

// Dispatch from main.cpp: cmd starts with "plo-"; argv after the command.
int plo_command(const std::string& cmd, int argc, char** argv) {
  if (cmd == "plo-build") return cmd_plo_build(argc, argv);
  if (cmd == "plo-info" && argc == 1) return cmd_plo_info(argv[0]);
  if (cmd == "plo-verify") return cmd_plo_verify(argc, argv);
  if (cmd == "plo-lookup") return cmd_plo_lookup(argc, argv);
  plo_usage("unknown command " + cmd);
}
