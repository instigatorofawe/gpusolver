// Shared helpers of the PL8 tests (docs/design/pl8.md §6): pot-limit / Omaha preflop spots, compiled through the
// spot layer's variant normalizer, and blueprints over them.
#pragma once

#include <cmath>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "gpusolver/thread_pool.hpp"
#include "spot/spot.hpp"

namespace pl8test {

using nlohmann::json;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;

inline std::vector<std::string> seat_ids(int n) {
  static const char* six[] = {"SB", "BB", "UTG", "HJ", "CO", "BTN"};
  std::vector<std::string> ids;
  for (int i = 0; i < n; ++i) ids.push_back(n <= 6 ? (n == 2 ? (i == 0 ? "BB" : "SB") : six[i]) : "S" + std::to_string(i));
  return ids;
}

inline std::unique_ptr<gs::ThreadPool> pool_of(int threads) {
  gs::ThreadPoolOptions o;
  o.num_threads = threads;
  o.spin_ns = 0;
  return std::make_unique<gs::ThreadPool>(o);
}

// plo_pot profile of tests/fixtures/mccfr/tree_counts.json (fold / check / call / max).
inline json pot_rules() { return json::parse(R"([{"allow": ["fold", "check", "call", "max"]}])"); }
// A pot-limit menu with sized raises that hit all-ins at short stacks.
inline json menu_rules() {
  return json::parse(R"([
    {"when": {"facing": "unopened"}, "allow": ["fold", "call", "raise", "max"], "raise": ["2.5bb"]},
    {"when": {"level": 1}, "allow": ["fold", "call", "raise", "max"], "raise": ["3x"]},
    {"allow": ["fold", "call", "max"]}])");
}

// A preflop spot: variant, limit, per-seat stacks in chips (bb = 100), optional ante, rake, postflop entries.
inline json spot(const std::string& variant, const std::string& limit, const std::vector<int>& stacks, const json& pre,
                 int ante = 0, bool rake = false, const json& postflop = json::array(), int max_players = 2) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", variant}, {"limit", limit}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  if (ante) s["game"]["ante"] = {{"mode", "each"}, {"amount", ante}};
  if (rake) s["game"]["rake"] = {{"pct", 5}, {"cap", 300}, {"no_flop_no_drop", true}};
  const auto ids = seat_ids(int(stacks.size()));
  s["seats"] = json::array();
  for (size_t i = 0; i < stacks.size(); ++i) s["seats"].push_back({{"id", ids[i]}, {"stack", stacks[i]}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"}, {"max_postflop_players", max_players}, {"preflop", pre}, {"postflop", postflop}};
  return s;
}

struct Built {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;  // null without postflop entries
};

// check_preflop_variant (or check_preflop for `engines`), compile, and the blueprint when the spot has postflop.
inline Built build(const json& s, bool engines = false, nlhe::BlueprintOptions o = {}) {
  Built b;
  const gs::spot::CheckResult r = engines ? gs::spot::check_preflop(s.dump()) : gs::spot::check_preflop_variant(s.dump());
  if (const auto* e = r.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
  b.normalized = r.normalized_json;
  rules::CompileResult cr = rules::compile_json(b.normalized);
  if (!cr.ok) throw std::runtime_error("compile");
  b.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  if (s["tree"].contains("postflop") && !s["tree"]["postflop"].empty())
    b.bp = std::make_shared<const nlhe::Blueprint>(*b.tree, b.normalized, o);
  return b;
}

// A small heads-up postflop entry: one bet size per street (pot fraction), one raise, raise cap 1.
inline json small_entry(const std::string& raise = "pot") {
  json t = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", raise}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", raise}}};
  t["raise_cap"] = {1, 1, 1};
  return {{"when", {{"players", 2}}}, {"tree", t}};
}
inline json coarse3_entry() {
  json t = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  return {{"when", {{"players", 3}}}, {"tree", t}};
}

// rules_tree.py case_spot (rules_testing.cpp) for a golden case of tests/fixtures/mccfr/tree_counts.json.
inline json case_spot(const json& golden, const json& c) {
  const int n = c.at("seats").get<int>();
  const double bb = golden.at("game").at("bb").get<double>();
  const auto names = gs::api::stub::mc_position_names(n);
  json seats = json::array();
  for (int i = 0; i < n; ++i) {
    const double st = c.contains("stacks_bb") ? c["stacks_bb"][size_t(i)].get<double>() : c.at("stack_bb").get<double>();
    seats.push_back({{"id", names[size_t(i)]}, {"stack", std::llround(st * bb)}});
  }
  json game = golden.at("game");
  if (c.contains("game")) game.update(c["game"]);
  if (c.contains("ante_bb"))
    game["ante"] = {{"mode", c.value("ante_mode", "each")}, {"amount", std::llround(c["ante_bb"].get<double>() * bb)}};
  json tree = golden.at("profiles").at(c.at("profile").get<std::string>()).at("tree");
  if (c.contains("max_postflop_players")) tree["max_postflop_players"] = c["max_postflop_players"];
  if (c.contains("capped_raises")) tree["capped_raises"] = c["capped_raises"];  // MC20a
  if (c.contains("open_limps")) tree["open_limps"] = c["open_limps"];  // MC21a
  if (c.contains("edits")) tree["edits"] = c["edits"];
  return {{"schema", "gs.spot/2"}, {"game", game}, {"seats", seats}, {"start", {{"street", "preflop"}}}, {"tree", tree}};
}

}  // namespace pl8test
