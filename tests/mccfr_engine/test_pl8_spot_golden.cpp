// PL8 G8 (docs/design/pl8.md §5): check_preflop's output on hold'em no-limit spots is pinned to main's. The fixture
// tests/fixtures/mccfr/pl8_check_preflop_nl.json was written by this test (PL8_WRITE_GOLDEN=<path>) built on main
// eda7c06b, before PL8 changed spot.cpp: per spot the spot key, an FNV-1a hash of the normalized JSON, the
// diagnostics (count and hash) and, for blueprint spots, a hash of every root's postflop projection. A change to the
// shared normalization in check_preflop_impl that would alter any hold'em no-limit key or projection fails here, which
// comparing check_preflop with check_preflop_variant (test_pl8_spot.cpp) cannot see.
//
// This file uses only check_preflop and APIs main has, so it builds there unchanged (with pl8_testing.hpp's build()
// calling check_preflop).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "pl8_testing.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

uint64_t fnv1a(const std::string& s, uint64_t h = 0xcbf29ce484222325ull) {
  for (unsigned char ch : s) {
    h ^= ch;
    h *= 0x100000001b3ull;
  }
  return h;
}

std::string hex(uint64_t h) {
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
  return buf;
}

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// The pinned record of one spot.
json record(const std::string& name, const json& spot, bool blueprint) {
  const gs::spot::CheckResult r = gs::spot::check_preflop(spot.dump());
  std::string diag;
  for (const auto& d : r.diagnostics) diag += std::to_string(d.severity) + "|" + d.pointer + "|" + d.message + "\n";
  json o = {{"name", name},
            {"key", r.spot_key},
            {"normalized_fnv", hex(fnv1a(r.normalized_json))},
            {"diagnostics", r.diagnostics.size()},
            {"diagnostics_fnv", hex(fnv1a(diag))}};
  if (blueprint && !r.first_error()) {
    const pl8test::Built b = pl8test::build(spot, true);
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < int(b.bp->roots().size()); ++i)
      h = fnv1a(b.bp->root_spot_n(i, gs::spot::kTemplateBoard) + "\n", h);
    for (int i = 0; i < int(b.bp->roots().size()); ++i)
      if (b.bp->root(i).players == 2) h = fnv1a(b.bp->root_spot(i, gs::spot::kTemplateBoard) + "\n", h);
    o["roots"] = b.bp->roots().size();
    o["projections_fnv"] = hex(h);
  }
  return o;
}

// Every hold'em no-limit golden case of tree_counts.json, plus spots with ranges, antes, rake, a range conflict and
// MC10 / MC14 blueprints (their projections).
json records() {
  const json g = read_json(fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "fixtures" / "mccfr" / "tree_counts.json");
  json out = json::array();
  for (const json& c : g["cases"]) {
    if (c.contains("game") && (c["game"].value("limit", "nl") != "nl" || c["game"].value("variant", "nlhe") != "nlhe"))
      continue;
    // MC20a's cases (capped_raises and its reference cases) and MC21a's (tree.edits) postdate the pinned main;
    // the existing records must stay byte for byte, which is what this test pins.
    if (c.value("source", "").find("MC20a") != std::string::npos) continue;
    if (c.value("source", "").find("MC21a") != std::string::npos) continue;
    out.push_back(record(c["name"].get<std::string>(), pl8test::case_spot(g, c), false));
  }
  json ranged = pl8test::spot("nlhe", "nl", {2333, 1517, 901}, pl8test::menu_rules(), 7, true);
  ranged["game"].erase("limit");
  ranged["seats"][0]["range"] = "AA,KK,QQ,AKs,AKo";
  ranged["seats"][1]["range"] = "22+,A2s+,KTs+";
  out.push_back(record("ranges_antes_rake_3", ranged, false));
  json conflict = pl8test::spot("nlhe", "nl", {1000, 1000, 1000}, pl8test::menu_rules());
  conflict["game"].erase("limit");
  for (int i = 0; i < 3; ++i) conflict["seats"][size_t(i)]["range"] = "AA";
  out.push_back(record("range_conflict_3", conflict, false));
  json hu = pl8test::spot("nlhe", "nl", {10000, 10000}, pl8test::menu_rules(), 0, true,
                          json::array({pl8test::small_entry("3x")}));
  hu["game"].erase("limit");
  out.push_back(record("blueprint_hu", hu, true));
  json three = pl8test::spot("nlhe", "nl", {10000, 7000, 10000}, pl8test::menu_rules(), 10, true,
                             json::array({pl8test::small_entry("3x"), pl8test::coarse3_entry()}), 3);
  three["game"].erase("limit");
  out.push_back(record("blueprint_three_way", three, true));
  return out;
}

}  // namespace

TEST(pl8_spot_check_preflop_pinned_to_main) {
  const json got = records();
  if (const char* path = std::getenv("PL8_WRITE_GOLDEN")) {
    std::ofstream(path) << json{{"source", "check_preflop on main eda7c06b (test_pl8_spot_golden.cpp)"},
                                {"spots", got}}
                               .dump(1)
                        << "\n";
    std::printf("  wrote %zu records to %s\n", got.size(), path);
    return;
  }
  const json want =
      read_json(fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "fixtures" / "mccfr" / "pl8_check_preflop_nl.json")["spots"];
  CHECK_EQ(got.size(), want.size());
  int differ = 0;
  for (size_t i = 0; i < got.size() && i < want.size(); ++i)
    if (got[i] != want[i]) {
      ++differ;
      std::printf("  differs: %s\n    got  %s\n    want %s\n", got[i]["name"].get<std::string>().c_str(),
                  got[i].dump().c_str(), want[i].dump().c_str());
    }
  std::printf("  %zu hold'em no-limit spots, %d differ from main\n", got.size(), differ);
  CHECK_EQ(differ, 0);
  CHECK(got.size() >= 43);
}
