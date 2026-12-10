#include "fixtures.hpp"

#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "mccfr_engine/preflop_backend.hpp"
#include "test_framework.hpp"

namespace gs::app::test {

using nlohmann::json;
namespace api = gs::api;

std::string source_path(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

SmallOpenValueBudget::SmallOpenValueBudget() {
  if (!gs::mccfr_engine::set_open_value_options(R"({"value_deals":16384,"value_seconds":0})"))
    throw std::logic_error("set_open_value_options refused the tests' budget");
}
SmallOpenValueBudget::~SmallOpenValueBudget() { gs::mccfr_engine::set_open_value_options(""); }

std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

namespace {
template <class T>
std::vector<T> vec(const json& j, const char* key) {
  std::vector<T> v;
  if (auto it = j.find(key); it != j.end())
    for (const auto& x : *it) v.push_back(x.get<T>());
  return v;
}

api::Status status(const json& j) {
  api::Status s;
  const std::string c = j.at("code").get<std::string>();
  static const char* names[] = {"ok",
                                "invalid_argument",
                                "parse_error",
                                "out_of_memory",
                                "metal_unavailable",
                                "not_found",
                                "busy",
                                "stale",
                                "cancelled",
                                "unsupported",
                                "io",
                                "format",
                                "internal"};
  for (int i = 0; i < 13; ++i)
    if (c == names[i]) s.code = api::Code(i);
  s.message = j.value("message", "");
  s.location = j.value("location", "");
  return s;
}

api::ActionKind action_kind(const std::string& s) {
  static const char* names[] = {"fold", "check", "call", "bet", "raise", "allin"};
  for (int i = 0; i < 6; ++i)
    if (s == names[i]) return api::ActionKind(i);
  if (s == "all_in") return api::ActionKind::kAllIn;
  throw std::runtime_error("action kind " + s);
}

api::NodeHeader header(const json& j) {
  api::NodeHeader h;
  h.path = j.at("path");
  h.pio_id = j.value("pio_id", "");
  const std::string kind = j.at("kind");
  h.kind = kind == "decision"        ? api::NodeKind::kDecision
           : kind == "chance"        ? api::NodeKind::kChance
           : kind == "terminal_fold" ? api::NodeKind::kTerminalFold
                                     : api::NodeKind::kTerminalShowdown;
  const std::string street = j.at("street");
  h.street = street == "flop"    ? api::Street::kFlop
             : street == "turn"  ? api::Street::kTurn
             : street == "river" ? api::Street::kRiver
                                 : api::Street::kPreflop;
  h.actor = j.at("actor");
  h.board = vec<int32_t>(j, "board");
  h.pot = j.at("pot");
  h.stacks = vec<int64_t>(j, "stacks");
  h.committed = vec<int64_t>(j, "committed");
  for (const auto& a : j.at("actions")) {
    api::Action x;
    x.kind = action_kind(a.at("kind"));
    x.seat = a.at("seat");
    x.street_to = a.at("street_to");
    x.total_commit = a.at("total_commit");
    x.pot_fraction = a.at("pot_fraction");
    x.token = a.at("token");
    x.pio_token = a.at("pio_token");
    x.label = a.at("label");
    h.actions.push_back(x);
  }
  h.action_freq = vec<double>(j, "action_freq");
  h.taken = j.value("taken", -1);
  return h;
}
}  // namespace

api::NavResult load_nav(const std::string& name) {
  const json d = json::parse(read_text(source_path("tests/fixtures/api/" + name + ".json")));
  api::NavResult r;
  r.status = status(d.at("status"));
  for (const auto& h : d.at("line")) r.line.push_back(header(h));
  const json& n = d.at("node");
  api::NodeView& v = r.node;
  v.status = status(n.at("status"));
  if (!v.status.ok()) return r;
  v.header = header(n.at("header"));
  for (const auto& s : n.at("seats")) v.seats.push_back({s.at("index"), s.at("id"), s.at("role")});
  v.resolved_path = n.value("resolved_path", "");
  v.iteration = n.value("iteration", 0u);
  v.values_iteration = n.value("values_iteration", 0u);
  v.present = vec<uint8_t>(n, "present");
  v.reach = vec<float>(n, "reach");
  v.strategy = vec<float>(n, "strategy");
  v.ev = vec<float>(n, "ev");
  v.equity = vec<float>(n, "equity");
  v.eqr = vec<float>(n, "eqr");
  v.action_ev = vec<float>(n, "action_ev");
  v.matchups = vec<float>(n, "matchups");
  v.made_category = vec<uint8_t>(n, "made_category");  // U7
  v.draw_flags = vec<uint16_t>(n, "draw_flags");
  v.seat_combos = vec<double>(n, "seat_combos");
  v.seat_ev = vec<double>(n, "seat_ev");
  v.seat_equity = vec<double>(n, "seat_equity");
  v.seat_eqr = vec<double>(n, "seat_eqr");
  v.action_freq = vec<double>(n, "action_freq");
  v.action_combos = vec<double>(n, "action_combos");
  v.action_ev_avg = vec<double>(n, "action_ev_avg");
  v.live_seats = vec<int32_t>(n, "live_seats");  // UA1 (gui_contracts.md §4.15)
  if (n.contains("flags")) {
    const json& f = n.at("flags");
    v.flags.abstracted = f.value("abstracted", false);
    v.flags.runouts = f.value("runouts", false);
    v.flags.locks = f.value("locks", false);
    v.flags.tree_edit = f.value("tree_edit", false);
    v.flags.postflop_available = f.value("postflop_available", false);
    const std::string p = f.value("postflop", "none");
    v.flags.postflop = p == "available"             ? api::PostflopState::kAvailable
                       : p == "multiway"            ? api::PostflopState::kMultiway
                       : p == "no_postflop"         ? api::PostflopState::kNoPostflop
                       : p == "abstraction_missing" ? api::PostflopState::kAbstractionMissing
                                                    : api::PostflopState::kNone;
    v.flags.postflop_reason = f.value("postflop_reason", "");
  }
  return r;
}

bool wait_until(double seconds, const std::function<bool()>& pred) {
  const auto end =
      std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds * gs::test::time_scale());
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return pred();
}

}  // namespace gs::app::test
