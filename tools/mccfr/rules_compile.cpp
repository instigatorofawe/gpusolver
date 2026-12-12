// mccfr_rules: the C++ rule compiler on the command line (MC3; docs/design/mc3.md). The same outputs as the
// reference interpreter tools/mccfr/rules_tree.py, so the two can be compared (tools/mccfr/compiler_diff.py).
//
//   mccfr_rules --counts SPOT                  counts of one spot (rules_tree.py --counts)
//   mccfr_rules --paths SPOT [--name NAME]     gs.pathvectors/2 of one spot (rules_tree.py --paths, no spot)
//   mccfr_rules --check GOLDEN                 every case of tests/fixtures/mccfr/tree_counts.json
//   mccfr_rules --batch SPOTS.jsonl [MAX]      one line per spot: {"counts", "vectors"} or {"diagnostics"};
//                                              MAX nodes (default 3000), past it {"too_large": true}
//   mccfr_rules --fuzz SEED N [SEATS [CAP [PL [CR [ED]]]]] N random spots (2..SEATS seats, caps 2..CAP, PL percent
//                                              pot-limit, CR percent with tree.capped_raises "rules", MC20a; ED
//                                              percent with random tree.edits, MC21a):
//                                              every tree has the properties of spot_v2.md §5.3-5.5
//                                              (rules_testing.hpp)
//   mccfr_rules --emit SEED N [SEATS [CAP [PL [CR [ED]]]]] the --fuzz spots as JSON lines
//   mccfr_rules --bench SPOT [REPS]            compile time (median of REPS, default 20)
// SPOT may be a gs.spot/2 or gs.spotdoc/2 file. Exit 0 = ok, 1 = a mismatch, violation or spot error.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

#include "mccfr/rules_testing.hpp"

using namespace gs::mccfr::rules;
using testing::json;

namespace {

std::string read_file(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot read " + path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::string stem(const std::string& path) {
  std::string s = path.substr(path.find_last_of('/') + 1);
  return s.substr(0, s.find_last_of('.'));
}

int print_diagnostics(const Diagnostics& d) {
  std::cout << json{{"diagnostics", testing::diagnostics_json(d)}}.dump() << "\n";
  return 1;
}

int check(const std::string& file) {
  const json golden = json::parse(read_file(file));
  int bad = 0;
  for (const json& c : golden["cases"]) {
    const CompileResult r = compile_json(testing::case_spot(golden, c).dump());
    std::string status = "ok";
    if (!r.ok) {
      status = "SPOT ERROR " + testing::diagnostics_json(r.diagnostics).dump();
    } else {
      auto diff = testing::compare_expect(c["expect"], testing::counts_json(r.tree.counts()));
      if (c.contains("expect_edits") && testing::edit_statuses_json(r) != c["expect_edits"])  // MC21a
        diff.push_back("edits: expected " + c["expect_edits"].dump() + ", got " + testing::edit_statuses_json(r).dump());
      if (!diff.empty()) {
        status = "MISMATCH";
        for (const std::string& x : diff) status += " | " + x;
      }
    }
    std::printf("%-28s %s\n", c["name"].get<std::string>().c_str(), status.c_str());
    bad += status != "ok";
  }
  std::printf("%zu cases, %d mismatches\n", golden["cases"].size(), bad);
  return bad ? 1 : 0;
}

int batch(const std::string& file, size_t max_nodes) {
  std::ifstream in(file);
  std::string line;
  CompileOptions o;
  o.max_nodes = max_nodes;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    const CompileResult r = compile_json(line, o);
    json out;
    if (r.too_large) {
      out = {{"too_large", true}};
    } else if (r.built && !r.edits.empty()) {
      // MC21a: a spot with tree.edits answers its tree (stale or refused edits left out), the edits' statuses
      // and the edit diagnostics; spots without edits answer exactly as before.
      out = {{"counts", testing::counts_json(r.tree.counts())},
             {"vectors", testing::path_vectors(r.tree, "")["nodes"]},
             {"edits", testing::edit_statuses_json(r)},
             {"edit_diagnostics", testing::edit_diagnostics_json(r)}};
    } else if (!r.ok) {
      out = {{"diagnostics", testing::diagnostics_json(r.diagnostics)}};
    } else {
      out = {{"counts", testing::counts_json(r.tree.counts())},
             {"vectors", testing::path_vectors(r.tree, "")["nodes"]}};
    }
    std::cout << out.dump() << "\n";
  }
  return 0;
}

int fuzz(uint64_t seed, uint64_t count, const testing::FuzzOptions& fo, bool emit) {
  CompileOptions o;
  o.max_nodes = 200000;
  uint64_t bad = 0, large = 0, nodes = 0, multiway_caps = 0, capped_rules = 0, edited_spots = 0, stale = 0, emptied = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < count; ++i) {
    const json doc = testing::random_spot(seed, i, fo);
    if (emit) {
      std::cout << doc.dump() << "\n";
      continue;
    }
    const bool edited = doc["tree"].contains("edits");
    o.provenance = edited;  // MC21a: check_properties tells edited nodes apart
    const CompileResult r = compile_json(doc.dump(), o);
    if (r.too_large) {
      ++large;
      continue;
    }
    if (edited && !r.built) {  // an edited decision left without an action: the edits' error, not a bug
      bool edits_error = false;
      for (const Diagnostic& d : r.diagnostics)
        edits_error |= d.severity == Diagnostic::kError && d.pointer.rfind("/tree/edits/", 0) == 0;
      if (edits_error) {
        ++emptied;
        continue;
      }
    }
    if (edited && r.built && !r.ok) {  // stale or refused edits: the tree without them must hold too
      ++stale;
      const std::string why = testing::check_properties(r.tree);
      if (!why.empty()) {
        ++bad;
        std::printf("FAIL %s: %s\n", why.c_str(), doc.dump().c_str());
      }
      continue;
    }
    std::string why;
    if (!r.ok)
      why = testing::diagnostics_json(r.diagnostics).dump();
    else
      why = testing::check_properties(r.tree);
    if (!why.empty()) {
      ++bad;
      std::printf("FAIL %s: %s\n", why.c_str(), doc.dump().c_str());
      continue;
    }
    nodes += r.tree.size();
    multiway_caps += doc["tree"]["max_postflop_players"].get<int>() > 2;
    capped_rules += doc["tree"].value("capped_raises", "allin") == "rules";
    edited_spots += edited;
  }
  if (emit) return 0;
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf(
      "%llu random spots (%llu with a cap above 2, %llu with capped_raises rules, %llu skipped past 200k "
      "nodes), "
      "%llu nodes, %.2f s: %llu failures\n",
      (unsigned long long)count, (unsigned long long)multiway_caps, (unsigned long long)capped_rules,
      (unsigned long long)large, (unsigned long long)nodes, s, (unsigned long long)bad);
  if (fo.edits_pct > 0)
    std::printf("tree edits: %llu spots built with every edit applied, %llu with stale or refused edits (checked "
                "without them), %llu refused (an edited decision without an action)\n",
                (unsigned long long)edited_spots, (unsigned long long)stale, (unsigned long long)emptied);
  return bad ? 1 : 0;
}

int bench(const std::string& file, int reps) {
  const ParsedSpot p = parse_rules_spot(read_file(file));
  if (!p.ok()) return print_diagnostics(p.diagnostics);
  std::vector<double> ms;
  size_t nodes = 0;
  for (int i = 0; i < reps; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    const CompileResult r = compile(p.spot);
    ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    if (!r.ok) return print_diagnostics(r.diagnostics);
    nodes = r.tree.size();
  }
  std::sort(ms.begin(), ms.end());
  std::printf("%zu nodes: median %.3f ms, min %.3f ms over %d compiles\n", nodes, ms[ms.size() / 2], ms[0],
              reps);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> a(argv + 1, argv + argc);
  try {
    if (a.size() >= 2 && (a[0] == "--counts" || a[0] == "--paths")) {
      const CompileResult r = compile_json(read_file(a[1]));
      if (!r.ok) return print_diagnostics(r.diagnostics);
      if (a[0] == "--counts")
        std::cout << testing::counts_json(r.tree.counts()).dump(1) << "\n";
      else
        std::cout
            << testing::path_vectors(r.tree, a.size() >= 4 && a[2] == "--name" ? a[3] : stem(a[1])).dump()
            << "\n";
      return 0;
    }
    if (a.size() >= 2 && a[0] == "--check") return check(a[1]);
    if (a.size() >= 2 && a[0] == "--batch") return batch(a[1], a.size() >= 3 ? std::stoull(a[2]) : 3000);
    if (a.size() >= 3 && (a[0] == "--fuzz" || a[0] == "--emit")) {
      testing::FuzzOptions fo;
      if (a.size() >= 4) fo.max_seats = std::stoi(a[3]);
      if (a.size() >= 5) fo.max_cap = std::stoi(a[4]);
      if (a.size() >= 6) fo.pot_limit_pct = std::stod(a[5]);
      if (a.size() >= 7) fo.capped_rules_pct = std::stod(a[6]);
      if (a.size() >= 8) fo.edits_pct = std::stod(a[7]);
      return fuzz(std::stoull(a[1]), std::stoull(a[2]), fo, a[0] == "--emit");
    }
    if (a.size() >= 2 && a[0] == "--bench") return bench(a[1], a.size() >= 3 ? std::stoi(a[2]) : 20);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mccfr_rules: %s\n", e.what());
    return 2;
  }
  std::fprintf(
      stderr,
      "usage: mccfr_rules --counts SPOT | --paths SPOT [--name N] | --check GOLDEN | --batch "
      "SPOTS.jsonl [MAX]"
      " | --fuzz SEED N [SEATS [CAP [PL [CR [ED]]]]] | --emit SEED N [SEATS [CAP [PL [CR [ED]]]]] | --bench SPOT "
      "[REPS]\n");
  return 2;
}
