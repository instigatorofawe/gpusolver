// MC3 (docs/design/mc3.md): the rule compiler (include/gpusolver/mccfr/preflop_tree.hpp) reproduces every
// tree-count golden (tests/fixtures/mccfr/tree_counts.json) and every preflop path vector
// (tests/fixtures/path/preflop) written by the reference interpreter tools/mccfr/rules_tree.py, the push/fold
// trees for 2-10 seats, the diagnostics of spot_v2.md §8, and the rule layer's guarantees on random spots.
// The node-for-node comparison with the interpreter on random spots is the CTest
// gpusolver_mccfr_compiler_diff.
#include <pthread.h>
#if defined(__linux__)
#include <link.h>
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../test_framework.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr/rules_testing.hpp"

using namespace gs::mccfr::rules;
using testing::json;

namespace {

std::string src(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }
json read_json(const std::string& file) {
  std::ifstream f(file);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

std::string read_text(const std::string& file) {
  std::ifstream f(file);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

json golden() {
  static const json g = read_json(src("tests/fixtures/mccfr/tree_counts.json"));
  return g;
}

json golden_case_spot(const std::string& name) {
  const json g = golden();
  for (const json& c : g["cases"])
    if (c["name"] == name) return testing::case_spot(g, c);
  return {};
}

CompileResult compile_doc(const json& doc, const CompileOptions& o = {}) {
  return compile_json(doc.dump(), o);
}

bool has(const Diagnostics& d, int32_t severity, const std::string& pointer, const std::string& text = "") {
  for (const Diagnostic& x : d)
    if (x.severity == severity && x.pointer == pointer && x.message.find(text) != std::string::npos)
      return true;
  return false;
}

void dump(const Diagnostics& d) {
  for (const Diagnostic& x : d)
    std::cerr << "    [" << x.severity << "] " << x.pointer << ": " << x.message << "\n";
}

// A 3-handed 100bb spot with the given tree members (JSON text without braces).
std::string spot3(const std::string& tree, const std::string& seats = "") {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50},)"
         R"("start":{"street":"preflop"},"seats":)" +
         (seats.empty()
              ? std::string(
                    R"([{"id":"SB","stack":10000},{"id":"BB","stack":10000},{"id":"BTN","stack":10000}])")
              : seats) +
         R"(,"tree":{"kind":"rules",)" + tree + "}}";
}

}  // namespace

TEST(mccfr_rules_position_names) {
  CHECK(position_names(2) == (std::vector<std::string>{"BB", "SB"}));
  CHECK(position_names(3) == (std::vector<std::string>{"SB", "BB", "BTN"}));
  CHECK(position_names(4) == (std::vector<std::string>{"SB", "BB", "CO", "BTN"}));
  CHECK(position_names(6) == (std::vector<std::string>{"SB", "BB", "UTG", "HJ", "CO", "BTN"}));
  CHECK(position_names(7) == (std::vector<std::string>{"SB", "BB", "UTG", "LJ", "HJ", "CO", "BTN"}));
  CHECK(position_names(10) ==
        (std::vector<std::string>{"SB", "BB", "UTG", "UTG+1", "UTG+2", "UTG+3", "LJ", "HJ", "CO", "BTN"}));
  CHECK(position_names(1).empty() && position_names(11).empty());
  CHECK(sb_seat(2) == 1 && bb_seat(2) == 0 && sb_seat(6) == 0 && bb_seat(6) == 1);
}

TEST(mccfr_rules_raise_sizes) {
  RaiseSize s;
  CHECK(parse_raise_size("2.5bb", s) && s.unit == RaiseSize::Unit::kBb && s.value == 2.5 &&
        s.per_caller_bb == 0);
  CHECK(parse_raise_size("3x+1bb/caller", s) && s.unit == RaiseSize::Unit::kTimes && s.value == 3 &&
        s.per_caller_bb == 1);
  CHECK(parse_raise_size("250c", s) && s.unit == RaiseSize::Unit::kChips && s.value == 250);
  CHECK(parse_raise_size("0.5bb", s) && s.value == 0.5);
  CHECK(raise_size_text(s) == "0.5bb");
  CHECK(parse_raise_size("2.20x+0.5bb/caller", s) && raise_size_text(s) == "2.2x+0.5bb/caller");
  for (const char* bad : {"", "bb", "0bb", "0.0x", "02bb", "-1bb", "1e2bb", "2.bb", "2.5", "2.5BB", "3x+1bb",
                          "3x+0bb/caller", " 3x", "3x ", "inf x", "3xx"})
    CHECK(!parse_raise_size(bad, s));
}

// Every golden of preflop_scope.md §2.3 and the semantics cases: all counts the case lists.
TEST(mccfr_rules_tree_counts) {
  const json g = golden();
  CHECK(g["cases"].size() >= size_t(34));
  for (const json& c : g["cases"]) {
    const CompileResult r = compile_doc(testing::case_spot(g, c));
    CHECK(r.ok);
    if (!r.ok) {
      dump(r.diagnostics);
      continue;
    }
    for (const std::string& d : testing::compare_expect(c["expect"], testing::counts_json(r.tree.counts()))) {
      CHECK(d.empty());
      std::cerr << "    " << c["name"].get<std::string>() << " " << d << "\n";
    }
    if (c.contains("expect_edits")) {  // MC21a: [status, decisions, changed, stale step] per edit
      CHECK(testing::edit_statuses_json(r) == c["expect_edits"]);
    }
  }
}

// Every node of every path vector, field for field (the interpreter's gs.pathvectors/2 shape).
TEST(mccfr_rules_path_vectors) {
  int files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(src("tests/fixtures/path/preflop"))) {
    if (entry.path().extension() != ".json") continue;
    const json doc = read_json(entry.path().string());
    ++files;
    const CompileResult r = compile_doc(doc["spot"]);
    CHECK(r.ok);
    if (!r.ok) continue;
    const json got = testing::path_vectors(r.tree, doc["name"].get<std::string>());
    CHECK(got["seats"] == doc["seats"] && got["positions"] == doc["positions"]);
    CHECK_EQ(got["nodes"].size(), doc["nodes"].size());
    for (size_t i = 0; i < got["nodes"].size() && i < doc["nodes"].size(); ++i)
      if (got["nodes"][i] != doc["nodes"][i]) {
        CHECK(got["nodes"][i] == doc["nodes"][i]);
        std::cerr << "    " << entry.path().filename() << " node " << i << ": " << got["nodes"][i].dump()
                  << " vs " << doc["nodes"][i].dump() << "\n";
        break;
      }
  }
  CHECK(files >= 7);
}

// Push/fold for 2-10 seats (equal 10bb stacks): 2^N - 2 decisions, 2^N - 1 terminals (N folds, C(N, k) k-way
// all-ins), no flop root.
TEST(mccfr_rules_pushfold_2_to_10) {
  for (int n = 2; n <= 10; ++n) {
    json seats = json::array();
    for (const std::string& id : position_names(n)) seats.push_back({{"id", id}, {"stack", 1000}});
    const json doc = {
        {"schema", "gs.spot/2"},
        {"game", {{"variant", "nlhe"}, {"bb", 100}, {"sb", 50}}},
        {"seats", seats},
        {"start", {{"street", "preflop"}}},
        {"tree", {{"kind", "rules"}, {"preflop", json::array({{{"allow", {"fold", "allin"}}}})}}}};
    const CompileResult r = compile_doc(doc);
    CHECK(r.ok);
    const TreeCounts& c = r.tree.counts();
    const int64_t p = int64_t(1) << n;
    CHECK_EQ(c.decisions, p - 2);
    CHECK_EQ(c.actions, 2 * (p - 2));
    CHECK_EQ(c.fold_terminals, int64_t(n));
    CHECK_EQ(c.allin_terminals, p - 1 - n);
    CHECK_EQ(c.flop_roots, int64_t(0));
    CHECK_EQ(int64_t(r.tree.size()), 2 * p - 3);
    int64_t binom = 1;  // C(n, k)
    for (int k = 1; k <= n; ++k) {
      binom = binom * (n - k + 1) / k;
      if (k >= 2) CHECK_EQ(c.allin_by_players[size_t(k)], binom);
    }
    CHECK(testing::check_properties(r.tree).empty());
  }
}

// The C4 tokens and paths: every node's path walks back to it; the walk's errors.
TEST(mccfr_rules_paths) {
  const CompileResult r = compile_json(read_text(src("schemas/examples/v2/6max_100bb.ispot")));
  CHECK(r.ok);
  if (!r.ok) return;
  const PreflopTree& t = r.tree;
  CHECK_EQ(t.counts().decisions, int64_t(522));
  CHECK(t.path(0) == "-");
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const PathWalk w = t.walk(t.path(id));
    if (w.error != PathWalk::kOk || w.line.back() != id) {
      CHECK(false);
      break;
    }
  }
  PathWalk w = t.walk("F/F/F/R250/F/R1000/C");
  CHECK(w.error == PathWalk::kOk && w.line.size() == 8);
  CHECK(t.node(w.line.back()).kind == NodeKind::kFlopRoot && t.node(w.line.back()).pot_type == PotType::k3bp);
  CHECK(t.walk("UTG:F/HJ:F/CO:F/BTN:R250").error == PathWalk::kOk);
  w = t.walk("HJ:F");
  CHECK(w.error == PathWalk::kSeatMismatch && w.location == "HJ:F");
  CHECK(t.walk("F/F/F/R300").error == PathWalk::kNoSuchAction);
  CHECK(t.walk("F//F").error == PathWalk::kMalformed);
  CHECK(t.walk("F/Q").error == PathWalk::kMalformed);
  w = t.walk("F/F/F/R250/F/C/DQsJh2h");
  CHECK(w.error == PathWalk::kPastFlop && w.location == "DQsJh2h" && w.line.size() == 7);
  CHECK(t.walk("DQsJh2h").error == PathWalk::kNotChance);
  CHECK(t.walk("F/F/F/F/F/F").error == PathWalk::kPastTerminal);
  // The SB completes when folded to; the BB has check or raise (no fold).
  w = t.walk("F/F/F/F/C");
  CHECK(w.error == PathWalk::kOk);
  const auto e = t.edges(w.line.back());
  CHECK(e.size() == 2 && e[0].kind == ActKind::kCheck && e[1].kind == ActKind::kRaise && e[1].to == 400);
  CHECK(t.node(w.line.back()).facing == Facing::kLimp && t.node(w.line.back()).rule == 2);
  // Dense decision indices and action offsets.
  CHECK_EQ(t.decision_nodes().size(), size_t(522));
  CHECK_EQ(t.action_offset(521) + t.node(t.decision_nodes()[521]).num_edges, int64_t(1125));
}

// gs.sol/2 tree/v2 of the preflop tree: header, record layout, value offsets; the fingerprint is pinned (a
// change means the tree changed: review it with the goldens, then update the number).
TEST(mccfr_rules_tree_v2) {
  const std::string text = read_text(src("schemas/examples/v2/6max_100bb.ispot"));
  const CompileResult r = compile_json(text);
  CHECK(r.ok);
  if (!r.ok) return;
  const std::vector<uint8_t> b = tree_v2_bytes(r.tree);
  const size_t rec = 32 + 4 * 6;
  CHECK_EQ(b.size(), 12 + r.tree.size() * rec);
  auto u32 = [&](size_t o) {
    return uint32_t(b[o]) | uint32_t(b[o + 1]) << 8 | uint32_t(b[o + 2]) << 16 | uint32_t(b[o + 3]) << 24;
  };
  auto u64 = [&](size_t o) { return uint64_t(u32(o)) | uint64_t(u32(o + 4)) << 32; };
  CHECK_EQ(u32(0), uint32_t(r.tree.size()));
  CHECK_EQ(u32(4), 6u);
  CHECK_EQ(u32(8), uint32_t(rec));
  // Root: no parent, a decision of UTG (seat 2) with 2 actions, pot 150, SB 50 and BB 100 committed.
  CHECK_EQ(u32(12), 0xFFFFFFFFu);
  CHECK(b[16] == 0 && b[17] == 0 && b[18] == 2 && b[19] == 0 && b[20] == 2 && b[21] == 0xFF);
  CHECK_EQ(u32(12 + 16), 150u);
  CHECK_EQ(u32(12 + 32), 50u);
  CHECK_EQ(u32(12 + 36), 100u);
  // Value offsets: 169 x (k - 1) per decision; the last decision's offset plus its own = 169 x (1125 - 522).
  uint64_t last = 0;
  int32_t last_id = -1;
  for (int32_t id = 0; id < int32_t(r.tree.size()); ++id)
    if (r.tree.node(id).kind == NodeKind::kDecision) {
      CHECK(u64(12 + size_t(id) * rec + 24) >= last);
      last = u64(12 + size_t(id) * rec + 24);
      last_id = id;
    }
  CHECK_EQ(last + 169 * uint64_t(r.tree.node(last_id).num_edges - 1), uint64_t(169) * (1125 - 522));
  // A flop root of a 3-bet pot: kind 4, live seats 2, pot type 3bp in flags bits 2-4, incoming call.
  const PathWalk w = r.tree.walk("F/F/F/R250/F/R1000/C");
  const size_t o = 12 + size_t(w.line.back()) * rec;
  CHECK(b[o + 4] == 4 && b[o + 6] == 2 && b[o + 7] == 4 && b[o + 10] == (2 << 2));
  CHECK_EQ(u32(o + 16), 50u + 1000u + 1000u);
  // Deterministic, and pinned.
  CHECK(tree_v2_bytes(compile_json(text).tree) == b);
  const uint64_t fp = fnv1a64(b);
  std::cerr << "    6-max v1 tree/v2: " << b.size() << " bytes, fnv1a64 " << std::hex << fp << std::dec
            << "\n";
  CHECK_EQ(fp, uint64_t(0xe915a633469c2ef3ull));
}

// The diagnostics of spot_v2.md §8 that belong to the rule layer, with their pointers.
TEST(mccfr_rules_diagnostics) {
  auto diags = [](const std::string& text) { return compile_json(text).diagnostics; };
  CHECK(has(diags("not json"), Diagnostic::kError, ""));
  CHECK(has(diags(R"({"schema":"gs.spot/1"})"), Diagnostic::kError, "/schema"));
  const std::string hu = read_json(src("schemas/examples/v2/S3_QsJh2h.ispot"))["spot"].dump();
  CHECK(has(diags(hu), Diagnostic::kError, "/start/street"));
  const std::string pf = R"("preflop":[{"allow":["fold","allin"]}])";
  // A gs.spotdoc/2 holding a spot: pointers under /spot.
  const json doc = read_json(src("schemas/examples/v2/6max_100bb.ispot"));
  CHECK(compile_json(doc.dump()).ok);
  json bad_doc = doc;
  bad_doc["spot"]["game"]["sb"] = 200;
  CHECK(has(compile_json(bad_doc.dump()).diagnostics, Diagnostic::kError, "/spot/game/sb", "sb > bb"));
  CHECK(has(diags(spot3(pf, R"([{"id":"A","stack":100}])")), Diagnostic::kError, "/seats"));
  CHECK(has(diags(spot3(pf, R"([{"id":"A","stack":100},{"id":"A","stack":100}])")), Diagnostic::kError,
            "/seats/1/id", "duplicate"));
  CHECK(has(diags(spot3(pf, R"([{"id":"A","stack":100},{"id":"B","stack":10.5}])")), Diagnostic::kError,
            "/seats/1/stack"));
  CHECK(has(diags(spot3(pf, R"([{"id":"A","stack":2000000000},{"id":"B","stack":2000000000}])")),
            Diagnostic::kError, "/seats", "32 bits"));
  CHECK(has(diags(spot3(R"("max_postflop_players":1,)" + pf)), Diagnostic::kError,
            "/tree/max_postflop_players"));
  CHECK(has(diags(spot3(R"("open_limp":true,)" + pf)), Diagnostic::kError, "/tree/open_limp"));
  CHECK(has(diags(spot3(R"("preflop":[{"allow":["fold","shove"]}])")), Diagnostic::kError,
            "/tree/preflop/0/allow/1"));
  CHECK(has(diags(spot3(R"("preflop":[{"allow":["raise"],"raise":["3x","2.5"]}])")), Diagnostic::kError,
            "/tree/preflop/0/raise/1"));
  CHECK(has(
      diags(spot3(
          R"("preflop":[{"allow":["raise"],"raise":["2bb","3bb","4bb","5bb","6bb","7bb","8bb","9bb","10bb"]}])")),
      Diagnostic::kError, "/tree/preflop/0/raise", "at most 8"));
  CHECK(has(diags(spot3(R"("preflop":[{"when":{"levels":1},"allow":["fold"]}])")), Diagnostic::kError,
            "/tree/preflop/0/when/levels"));
  CHECK(has(diags(spot3(R"("preflop":[{"when":{"facing":["open"]},"allow":["fold"]}])")), Diagnostic::kError,
            "/tree/preflop/0/when/facing/0"));
  CHECK(has(diags(spot3(R"("preflop":[{"when":{"position":["MP"]},"allow":["fold"]}])")), Diagnostic::kError,
            "/tree/preflop/0/when/position/0"));
  CHECK(has(diags(spot3(R"("preflop":[{"allow":["fold"],"rasie":["3x"]}])")), Diagnostic::kError,
            "/tree/preflop/0/rasie"));
  CHECK(has(diags(spot3(R"("preflop":[],"postflop":[])")), Diagnostic::kError, "/tree/preflop"));
  CHECK(has(
      diags(spot3(
          pf +
          R"(,"postflop":[{"when":{"pot_type":["srp"]},"tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"33"}]}}}])")),
      Diagnostic::kError, "/tree/postflop/0/tree/sizes/flop/0/seat"));
  // Warnings: a position the seat count lacks, an unreachable rule, sizes without `raise`; the tree still
  // builds.
  const CompileResult w = compile_json(
      spot3(R"("preflop":[{"when":{"position":["CO"]},"allow":["fold","call","check"],"raise":["3x"]},)"
            R"({"allow":["fold","allin"]},{"when":{"level":1},"allow":["fold","call"]}])"));
  CHECK(w.ok);
  CHECK(has(w.diagnostics, Diagnostic::kWarning, "/tree/preflop/0/when/position", "CO"));
  CHECK(has(w.diagnostics, Diagnostic::kWarning, "/tree/preflop/0/raise"));
  CHECK(has(w.diagnostics, Diagnostic::kWarning, "/tree/preflop/2/when", "unreachable"));
  CHECK(has(w.diagnostics, Diagnostic::kInfo, "/tree/preflop/0"));  // never used: no CO at 3 seats
  CHECK(!has(w.diagnostics, Diagnostic::kInfo, "/tree/preflop/1"));
  // HU: BTN is an alias of the SB, no warning.
  const std::string hu_seats = R"([{"id":"BB","stack":10000},{"id":"SB","stack":10000}])";
  const CompileResult alias =
      compile_json(spot3(R"("preflop":[{"when":{"position":["BTN"]},"allow":["fold","allin"]},)"
                         R"({"allow":["fold","call","check"]}])",
                         hu_seats));
  CHECK(alias.ok && !has(alias.diagnostics, Diagnostic::kWarning, "/tree/preflop/0/when/position"));
  CHECK(alias.ok && alias.tree.edges(0).back().kind == ActKind::kAllIn);
  // Only `check`: facing the blinds nothing is legal (the message names the path).
  const CompileResult none = compile_json(spot3(R"("preflop":[{"allow":["check"]}])"));
  CHECK(!none.ok && has(none.diagnostics, Diagnostic::kError, "/tree/preflop", "no legal action at -"));
  // Wrong-typed members are diagnostics, never exceptions (nlohmann's value() would throw).
  CHECK(has(diags(R"({"schema":5})"), Diagnostic::kError, "/schema"));
  CHECK(has(diags(R"({"schema":"gs.spotdoc/2","spot":{"schema":"gs.spot/2","start":{"street":7}}})"),
            Diagnostic::kError, "/spot/start/street"));
  CHECK(has(diags(R"({"schema":"gs.spot/2","start":{"street":"preflop"},"tree":{"kind":3}})"),
            Diagnostic::kError, "/tree/kind"));
  {
    json a = json::parse(spot3(pf));
    a["game"]["ante"] = {{"mode", 1}, {"amount", 10}};
    CHECK(has(diags(a.dump()), Diagnostic::kError, "/game/ante/mode"));
  }
  // Arrays where the schema wants arrays (a string `allow` would be a set of characters to the interpreter);
  // `facing` may be a single string.
  CHECK(has(diags(spot3(R"("preflop":[{"allow":"fold"}])")), Diagnostic::kError, "/tree/preflop/0/allow"));
  CHECK(has(diags(spot3(R"("preflop":[{"when":{"position":"BTN"},"allow":["fold"]},{"allow":["fold"]}])")),
            Diagnostic::kError, "/tree/preflop/0/when/position"));
  CHECK(has(diags(spot3(R"("preflop":[{"when":{"seat":"BTN"},"allow":["fold"]},{"allow":["fold"]}])")),
            Diagnostic::kError, "/tree/preflop/0/when/seat"));
  CHECK(has(
      diags(spot3(pf + R"(,"postflop":[{"when":{"pot_type":"srp"},"tree":{"kind":"sizes","sizes":{}}}])")),
      Diagnostic::kError, "/tree/postflop/0/when/pot_type"));
  CHECK(compile_json(spot3(R"("preflop":[{"when":{"facing":"limp"},"allow":["fold","check"]},)"
                           R"({"allow":["fold","call","check"]}])"))
            .ok);
  // Seat ids follow the schema's pattern: node paths prefix steps with "<id>:".
  for (const char* id : {"A:B", "A/B", "1A", "", "ABCDEFGHIJKLMNOPQ"})
    CHECK(has(diags(spot3(pf, std::string(R"([{"id":")") + id + R"(","stack":100},{"id":"B","stack":100}])")),
              Diagnostic::kError, "/seats/0/id", "a letter"));
  CHECK(compile_json(spot3(pf, R"([{"id":"UTG+1","stack":100},{"id":"b_2","stack":100}])")).ok);
  // Too large for the node budget.
  CompileOptions tiny;
  tiny.max_nodes = 10;
  const CompileResult big = compile_json(doc.dump(), tiny);
  CHECK(!big.ok && big.too_large &&
        has(big.diagnostics, Diagnostic::kError, "/tree/preflop", "more than 10 nodes"));
}

// A rule that re-raises by the minimum makes lines as long as stack / min-raise. The expansion is iterative,
// so a deep line needs no call stack (check_spot runs on GUI workers); past CompileOptions::max_depth actions
// on one line the compile stops with a diagnostic instead.
namespace {
std::string min_raise_spot(int64_t stack, bool fold_call_late) {
  const std::string s = std::to_string(stack);
  return std::string(
             R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"sb":1},"seats":[{"id":"A","stack":)") +
         s + R"(},{"id":"B","stack":)" + s +
         R"(}],"start":{"street":"preflop"},"tree":{"kind":"rules","preflop":[)" +
         (fold_call_late ? R"({"when":{"level_gte":10},"allow":["raise","fold","call"],"raise":["1c"]},)"
                         : "") +
         R"({"allow":["raise"],"raise":["1c"]}]}})";
}

// pthread_create with the given stack size and argument; 0 on success.
int start_thread(pthread_t& th, size_t stack, void* (*fn)(void*), void* arg) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  int rc = pthread_attr_setstacksize(&attr, stack);
  if (rc == 0) rc = pthread_create(&th, &attr, fn, arg);
  pthread_attr_destroy(&attr);
  return rc;
}

// Bytes of static TLS (every loaded module's PT_TLS segment, aligned). glibc carves it out of a thread's
// requested stack size (about 370 KB in gpusolver_tests, more as libraries are linked in); macOS does not.
size_t static_tls_bytes() {
#if defined(__linux__)
  size_t total = 0;
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t, void* data) -> int {
        for (int k = 0; k < info->dlpi_phnum; ++k)
          if (info->dlpi_phdr[k].p_type == PT_TLS) {
            const size_t a = std::max<size_t>(size_t(info->dlpi_phdr[k].p_align), 1);
            *static_cast<size_t*>(data) += (size_t(info->dlpi_phdr[k].p_memsz) + a - 1) / a * a;
          }
        return 0;
      },
      &total);
  return total;
#else
  return 0;
#endif
}

// Runs f on a thread with about 256 KB of usable stack (macOS's std::thread default is 512 KB): the static TLS
// plus 64 KB for glibc's thread descriptor and the TLS surplus, plus 256 KB. (Probing for the smallest size
// pthread_create accepts did not work: glibc can accept a size that leaves almost no stack, and the probe
// thread itself then crashed on Linux arm64.)
template <class F>
void on_small_stack(F f) {
  const size_t base = static_tls_bytes() + (size_t(64) << 10);
  pthread_t th;
  const int rc = start_thread(
      th, base + (size_t(256) << 10),
      [](void* p) -> void* {
        (*static_cast<F*>(p))();
        return nullptr;
      },
      &f);
  CHECK_EQ(rc, 0);
  if (rc == 0) pthread_join(th, nullptr);
}
}  // namespace

TEST(mccfr_rules_deep_lines) {
  // 16,000-chip stacks, bb 2: about 8,000 min-raises on the longest line (the recursive expansion overflowed
  // a 512 KB stack at 1,600 chips).
  CompileResult deep;
  on_small_stack([&] { deep = compile_json(min_raise_spot(16000, true)); });
  CHECK(deep.ok);
  std::vector<size_t> depth(deep.tree.size(), 0);  // pre-order: a parent's id is below its children's
  size_t longest = 0;
  for (int32_t id = 1; id < int32_t(deep.tree.size()); ++id) {
    depth[size_t(id)] = depth[size_t(deep.tree.node(id).parent)] + 1;
    longest = std::max(longest, depth[size_t(id)]);
  }
  CHECK(longest > 7900 && longest <= 10000);
  CHECK(testing::check_properties(deep.tree).empty());
  // The same spot under a tighter depth budget, and a raise-only rule with 1e9-chip stacks (5e8 actions on
  // its only line): a diagnostic, never a crash.
  CompileOptions shallow;
  shallow.max_depth = 1000;
  const CompileResult cut = compile_json(min_raise_spot(16000, true), shallow);
  CHECK(!cut.ok && cut.too_large &&
        has(cut.diagnostics, Diagnostic::kError, "/tree/preflop", "more than 1000 actions"));
  CompileResult endless;
  on_small_stack([&] { endless = compile_json(min_raise_spot(1000000000, false)); });
  CHECK(!endless.ok && endless.too_large &&
        has(endless.diagnostics, Diagnostic::kError, "/tree/preflop", "CompileOptions::max_depth"));
}

// A raise size past every stack (any number of digits is schema-valid) is dropped on every platform: no
// out-of-range float-to-integer conversion.
TEST(mccfr_rules_huge_size) {
  const std::string spot =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":100,"sb":50},"seats":[{"id":"A","stack":10000},)"
      R"({"id":"B","stack":10000}],"start":{"street":"preflop"},"tree":{"kind":"rules","preflop":[)"
      R"({"when":{"level":0},"allow":["fold","call","check","raise"],"raise":["99999999999999999999999bb"]},)"
      R"({"allow":["fold","call","check"]}]}})";
  // The third: 1e308 bb per caller is inf in chips, and inf x 0 callers at the root is NaN.
  for (const std::string& size :
       {std::string("99999999999999999999999bb"), std::string("9999999999999999999999999999999999999x"),
        "1c+1" + std::string(308, '0') + "bb/caller"}) {
    std::string s = spot;
    s.replace(s.find("99999999999999999999999bb"), 25, size);
    const CompileResult r = compile_json(s);
    CHECK(r.ok);
    if (!r.ok) continue;
    std::string root;
    for (const Edge& e : r.tree.edges(0)) root += PreflopTree::token(e) + " ";
    CHECK(root == "F C ");
    const PathWalk w = r.tree.walk("C");
    CHECK(w.error == PathWalk::kOk);
    if (w.error == PathWalk::kOk) CHECK_EQ(r.tree.edges(w.line.back()).size(), size_t(1));
  }
}

// Settings, not structure: open_limps and max_postflop_players change the tree of the same rule list.
TEST(mccfr_rules_settings) {
  const json g = golden();
  json limps = golden_case_spot("limps_6_100bb"), off = golden_case_spot("limps_off_6_100bb");
  CHECK(limps["tree"]["open_limps"] == true);
  const CompileResult on = compile_doc(limps), no = compile_doc(off);
  CHECK(on.ok && no.ok);
  CHECK_EQ(on.tree.counts().decisions, int64_t(773));
  CHECK_EQ(no.tree.counts().decisions, int64_t(521));
  CHECK(testing::check_properties(on.tree).empty() && testing::check_properties(no.tree).empty());
  // A cap of 3 (MC14's option) and 4 (a later multiway engine): 3- and 4-way flop roots appear, never more.
  for (int cap : {3, 4}) {
    json s = limps;
    s["tree"]["max_postflop_players"] = cap;
    const CompileResult r = compile_doc(s);
    CHECK(r.ok);
    int max_live = 0;
    for (const Node& nd : r.tree.nodes())
      if (nd.kind == NodeKind::kFlopRoot) max_live = std::max<int>(max_live, nd.live);
    CHECK_EQ(max_live, cap);
    CHECK(testing::check_properties(r.tree).empty());
  }
}

// tree.postflop: the first matching entry per flop root (pot type, players); none = a leaf.
TEST(mccfr_rules_postflop_match) {
  json s = golden_case_spot("v1_2_100bb");
  const json tree = {{"kind", "sizes"}, {"sizes", json::object()}};
  s["tree"]["postflop"] =
      json::array({{{"when", {{"pot_type", {"srp"}}}}, {"tree", tree}},
                   {{"when", {{"pot_type", {"3bp", "4bp"}}, {"players", 2}}}, {"tree", tree}}});
  const CompileResult r = compile_doc(s);
  CHECK(r.ok);
  int seen = 0;
  for (const Node& nd : r.tree.nodes()) {
    if (nd.kind != NodeKind::kFlopRoot) continue;
    ++seen;
    const int want = nd.pot_type == PotType::kSrp                                     ? 0
                     : (nd.pot_type == PotType::k3bp || nd.pot_type == PotType::k4bp) ? 1
                                                                                      : -1;
    CHECK_EQ(int(nd.postflop), want);
  }
  CHECK_EQ(seen, 7);
}

// The guarantees of the rule layer on random spots: 2-10 seats, caps 2-5, open limps on and off.
TEST(mccfr_rules_fuzz) {
  testing::FuzzOptions fo;
  fo.max_seats = 10;
  fo.max_cap = 5;
  CompileOptions o;
  o.max_nodes = 100000;
  int done = 0, failed = 0;
  for (uint64_t i = 0; i < 3000; ++i) {
    const json doc = testing::random_spot(7, i, fo);
    const CompileResult r = compile_doc(doc, o);
    if (r.too_large) continue;
    ++done;
    const std::string why =
        r.ok ? testing::check_properties(r.tree) : testing::diagnostics_json(r.diagnostics).dump();
    if (!why.empty() && failed++ < 3) std::cerr << "    " << why << "\n    " << doc.dump() << "\n";
  }
  CHECK_EQ(failed, 0);
  CHECK(done > 2500);
}

// MC8 (docs/design/mc8.md): tree.leaf_model. Absent = equity; eqr without params = the default table; params
// override single entries; every malformed member is a diagnostic at its pointer; EQR needs a cap of at most 3.
TEST(mc8_leaf_model_parse) {
  json s = golden_case_spot("v1_6_100bb");
  {
    const ParsedSpot p = parse_rules_spot(s.dump());
    CHECK(p.ok());
    CHECK(p.spot.leaf.kind == LeafKind::kEquity);
  }
  s["tree"]["leaf_model"] = {{"kind", "eqr"}};
  {
    const ParsedSpot p = parse_rules_spot(s.dump());
    CHECK(p.ok());
    CHECK(p.spot.leaf.kind == LeafKind::kEqr);
    CHECK(p.spot.leaf.eqr == default_eqr_factors());
  }
  s["tree"]["leaf_model"]["params"] = {{"heads_up", {{"srp", {0.8, 1.2}}}}, {"three_way", {{"3bp", {0.5, 1, 2}}}}};
  {
    const ParsedSpot p = parse_rules_spot(s.dump());
    CHECK(p.ok());
    const EqrFactors d = default_eqr_factors();
    CHECK_EQ(p.spot.leaf.factor(PotType::kSrp, 2, 0), 0.8);
    CHECK_EQ(p.spot.leaf.factor(PotType::kSrp, 2, 1), 1.2);
    CHECK_EQ(p.spot.leaf.factor(PotType::k3bp, 3, 0), 0.5);
    CHECK_EQ(p.spot.leaf.factor(PotType::k3bp, 3, 2), 2.0);
    CHECK_EQ(p.spot.leaf.factor(PotType::k3bp, 2, 0), d.heads_up[2][0]);  // untouched entries keep the defaults
    CHECK_EQ(p.spot.leaf.factor(PotType::kLimped, 3, 1), d.three_way[0][1]);
  }
  const struct {
    json model;
    const char* pointer;
  } bad[] = {
      {{{"kind", "solver"}}, "/tree/leaf_model/kind"},
      {json("eqr"), "/tree/leaf_model"},
      {{{"kind", "equity"}, {"params", {{"heads_up", json::object()}}}}, "/tree/leaf_model/params"},
      {{{"kind", "eqr"}, {"spr", 1}}, "/tree/leaf_model/spr"},
      {{{"kind", "eqr"}, {"params", {{"ip", 1.05}}}}, "/tree/leaf_model/params/ip"},
      {{{"kind", "eqr"}, {"params", {{"heads_up", {{"srp", {0.9}}}}}}}, "/tree/leaf_model/params/heads_up/srp"},
      {{{"kind", "eqr"}, {"params", {{"heads_up", {{"srp", {0.0, 1.0}}}}}}}, "/tree/leaf_model/params/heads_up/srp"},
      {{{"kind", "eqr"}, {"params", {{"three_way", {{"6bp", {1, 1, 1}}}}}}}, "/tree/leaf_model/params/three_way/6bp"},
      {{{"kind", "eqr"}, {"params", {{"three_way", {{"srp", {1, "x", 1}}}}}}}, "/tree/leaf_model/params/three_way/srp"},
  };
  for (const auto& b : bad) {
    json x = golden_case_spot("v1_6_100bb");
    x["tree"]["leaf_model"] = b.model;
    const ParsedSpot p = parse_rules_spot(x.dump());
    const bool ok = has(p.diagnostics, Diagnostic::kError, b.pointer);
    if (!ok) {
      std::cerr << "  expected an error at " << b.pointer << " for " << b.model.dump() << ":\n";
      dump(p.diagnostics);
    }
    CHECK(ok);
  }
  // EQR factors exist for flops of 2 and 3 players: a cap of 4 is refused with EQR, allowed with equity leaves.
  json cap4 = golden_case_spot("v1_6_100bb");
  cap4["tree"]["max_postflop_players"] = 4;
  CHECK(compile_doc(cap4).ok);
  cap4["tree"]["leaf_model"] = {{"kind", "eqr"}};
  const CompileResult r = compile_doc(cap4);
  CHECK(!r.ok);
  CHECK(has(r.diagnostics, Diagnostic::kError, "/tree/leaf_model", "at most 3"));
}

// The EQR split: factor x equity, normalized; equal factors give the equities back; no equity at all (no
// such deal) splits equally.
TEST(mc8_eqr_split) {
  double sh[3];
  const double f2[2] = {0.9, 1.1}, e2[2] = {0.5, 0.5};
  eqr_split(2, f2, e2, sh);
  CHECK_NEAR(sh[0], 0.45, 1e-15);
  CHECK_NEAR(sh[0] + sh[1], 1.0, 1e-15);
  const double f3[3] = {0.84, 0.95, 1.12}, e3[3] = {0.2, 0.3, 0.5};
  eqr_split(3, f3, e3, sh);
  const double tot = 0.84 * 0.2 + 0.95 * 0.3 + 1.12 * 0.5;
  CHECK_NEAR(sh[0], 0.84 * 0.2 / tot, 1e-15);
  CHECK_NEAR(sh[2], 1.12 * 0.5 / tot, 1e-15);
  CHECK_NEAR(sh[0] + sh[1] + sh[2], 1.0, 1e-15);
  const double ones[3] = {1, 1, 1};
  eqr_split(3, ones, e3, sh);
  CHECK_NEAR(sh[1], 0.3, 1e-15);
  const double zero[3] = {0, 0, 0};
  eqr_split(3, f3, zero, sh);
  CHECK_NEAR(sh[1], 1.0 / 3, 1e-15);
  // In position realizes more than out of position in every pot type but 5-bet+, which is treated as all-in.
  const EqrFactors d = default_eqr_factors();
  for (size_t t = 0; t < 4; ++t) {
    CHECK(d.heads_up[t][0] < d.heads_up[t][1]);
    CHECK(d.three_way[t][0] < d.three_way[t][1] && d.three_way[t][1] < d.three_way[t][2]);
  }
  CHECK(d.heads_up[4][0] == d.heads_up[4][1]);
}

// The relaxed cap: with max_postflop_players 3 a third player may call an open behind a cold caller and the
// pot reaches a three-way flop; with 2 the same seat may only fold or go all-in (the cap rule). A fourth seat
// entering is capped either way. The three-way root's EQR factors follow the postflop order of its seats.
TEST(mc8_cap3_third_caller) {
  json s = golden_case_spot("v1_6_100bb");  // SB, BB, UTG, HJ, CO, BTN; open 2.5bb, 3-bet 3x / 4x
  auto menu = [](const PreflopTree& t, const std::string& path) {
    const PathWalk w = t.walk(path);
    if (w.error != PathWalk::kOk || t.node(w.line.back()).kind != NodeKind::kDecision) return std::string("?");
    std::string m;
    for (const Edge& e : t.edges(w.line.back())) m += (m.empty() ? "" : " ") + PreflopTree::token(e);
    return m;
  };
  auto check_menu = [&](const PreflopTree& t, const std::string& path, const std::string& want) {
    const std::string got = menu(t, path);
    if (got != want) std::cerr << "  menu at " << path << ": " << got << ", expected " << want << "\n";
    CHECK(got == want);
  };
  const CompileResult two = compile_doc(s);
  CHECK(two.ok);
  // UTG opens, HJ calls: CO is the third seat in.
  check_menu(two.tree, "R250/C", "F A10000");
  s["tree"]["max_postflop_players"] = 3;
  s["tree"]["leaf_model"] = {{"kind", "eqr"}};
  const CompileResult three = compile_doc(s);
  CHECK(three.ok);
  CHECK(testing::check_properties(three.tree).empty());
  check_menu(three.tree, "R250/C", "F C R750 A10000");
  // After CO's call a fourth seat would enter: BTN, SB and BB may only fold or go all-in.
  check_menu(three.tree, "R250/C/C", "F A10000");
  check_menu(three.tree, "R250/C/C/F", "F A10000");
  check_menu(three.tree, "R250/C/C/F/F", "F A10000");
  const PathWalk w = three.tree.walk("R250/C/C/F/F/F");
  CHECK(w.error == PathWalk::kOk);
  const int32_t root = w.line.back();
  const Node& nd = three.tree.node(root);
  CHECK(nd.kind == NodeKind::kFlopRoot);
  CHECK_EQ(int(nd.live), 3);
  CHECK(nd.pot_type == PotType::kSrp);
  CHECK_EQ(three.tree.pot(root), int64_t(50 + 100 + 3 * 250));
  // Factors: UTG, HJ, CO in postflop order (OOP, MID, IP); the folded seats 0.
  const auto f = eqr_factors_at(three.tree, root);
  const EqrFactors d = default_eqr_factors();
  CHECK_EQ(f[0], 0.0);
  CHECK_EQ(f[1], 0.0);
  CHECK_EQ(f[2], d.three_way[1][0]);
  CHECK_EQ(f[3], d.three_way[1][1]);
  CHECK_EQ(f[4], d.three_way[1][2]);
  CHECK_EQ(f[5], 0.0);
  // A heads-up root: the BB defends against the BTN (BB OOP, BTN IP).
  const PathWalk hu = three.tree.walk("F/F/F/R250/F/C");
  CHECK(hu.error == PathWalk::kOk && three.tree.node(hu.line.back()).kind == NodeKind::kFlopRoot);
  const auto fh = eqr_factors_at(three.tree, hu.line.back());
  CHECK_EQ(fh[1], d.heads_up[1][0]);
  CHECK_EQ(fh[5], d.heads_up[1][1]);
  // Three-way roots exist only with the relaxed cap; never more than three live seats.
  int roots3 = 0, max_live = 0;
  for (const Node& x : three.tree.nodes())
    if (x.kind == NodeKind::kFlopRoot) {
      roots3 += x.live == 3;
      max_live = std::max<int>(max_live, x.live);
    }
  CHECK(roots3 > 0);
  CHECK_EQ(max_live, 3);
  for (const Node& x : two.tree.nodes())
    if (x.kind == NodeKind::kFlopRoot) CHECK_EQ(int(x.live), 2);
  // Not a flop root: refused.
  bool threw = false;
  try {
    (void)eqr_factors_at(three.tree, 0);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
