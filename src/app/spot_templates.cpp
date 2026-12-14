#include "app/spot_templates.hpp"

#include <nlohmann/json.hpp>

#include "app/preflop.hpp"
#include "app/spot_document.hpp"

namespace gs::app {

using nlohmann::json;

const std::vector<BuiltinSetup>& builtin_setups() {
  // 10 chips = 1 bb. Single-raised pots: open 2.5bb, the big blind calls (5.5bb pot with the small blind's
  // dead 0.5bb). 3-bet pot: 11bb 3-bet called (23bb pot with the big blind's dead 1bb).
  static const std::vector<BuiltinSetup> k = {
      {"srp_bb_btn", "SRP BB vs BTN 100bb", "BB", "BTN",
       "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s",
       "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s",
       55, 975, 10,
       {{"33", ""}, {"75", "3x"}, {"75", "3x"}}},
      {"srp_bb_co", "SRP BB vs CO 100bb", "BB", "CO",
       "99-22,AJs-A2s,AJo-A9o,KJs-K5s,KJo-KTo,QJs-Q7s,QJo,J7s+,T7s+,97s+,86s+,75s+,64s+,54s",
       "22+,A2s+,A8o+,K7s+,KTo+,Q8s+,QTo+,J8s+,JTo,T8s+,97s+,86s+,76s,65s,54s",
       55, 975, 10,
       {{"33", ""}, {"75", "3x"}, {"75", "3x"}}},
       {"3bp_sb_btn", "3-bet pot SB vs BTN 100bb", "SB", "BTN",
        "QQ+,AKs,AKo,AQs-ATs,A5s-A4s,KQs,KJs,QJs,JTs,T9s,98s,AQo",
        "JJ-22,AJs-A2s,AQo-ATo,KQs-K9s,KQo-KJo,QJs-Q9s,JTs-J9s,T9s-T8s,98s,87s,76s,65s,54s",
        230, 890, 10,
        {{"33, 75", ""}, {"75", "3x"}, {"75, a", "3x"}},
        "nlhe", "nl"},
  };
  return k;
}

const std::vector<BuiltinSetup>& plo_builtin_setups() {
  // PL7a (plo_ui.md §3.2): PLO4 pot-limit SRP presets (pot 12, stacks 94/94, bb 1).
  static const std::vector<BuiltinSetup> k = {
      {"plo_pl_75_pot", "Pot-limit: bet 75%, raise pot", "BB", "BTN", "15%", "25%", 12, 94, 1,
       {{"75%, pot", "pot"}, {"75%, pot", "pot"}, {"75%, pot", "pot"}}, "plo4", "pl"},
      {"plo_pl_two_sizes", "Pot-limit: two sizes", "BB", "BTN", "15%", "25%", 12, 94, 1,
       {{"33%, pot", "pot"}, {"50%, pot", "pot"}, {"50%, pot", "pot"}}, "plo4", "pl"},
      {"plo_pl_blueprint", "Pot-limit: blueprint menu", "BB", "BTN", "15%", "25%", 12, 94, 1,
       {{"33%, pot", "pot"}, {"33%, pot", "pot"}, {"33%, pot", "pot"}}, "plo4", "pl"},
  };
  return k;
}

std::vector<SetupTemplate> setup_templates(const std::vector<SpotTemplate>& files, std::string_view variant_family) {
  std::vector<SetupTemplate> v;
  const auto& builtins = variant_family == "omaha" ? plo_builtin_setups() : builtin_setups();
  for (const auto& b : builtins) v.push_back({"builtin:" + b.id, b.title, {}, true});
  for (const auto& f : files) v.push_back({"file:" + f.id, f.title, f.path, false});
  return v;
}

std::string builtin_spot_json(const BuiltinSetup& s, const std::string& board) {
  static constexpr const char* kStreet[] = {"flop", "turn", "river"};
  const size_t cards = board.size() / 2;
  const bool pl = s.limit == "pl";
  json sizes = json::object();
  for (int st = 0; st < 3; ++st) {
    json a = json::array();
    for (const std::string& seat : {s.oop_id, s.ip_id})
      a.push_back({{"seat", seat}, {"bet", s.sizes[st][0]}, {"raise", s.sizes[st][1]}});
    sizes[kStreet[st]] = a;
  }
  sizes["donk"] = {{"turn", ""}, {"river", ""}};
  const auto num = [](double v) { return v == double(int64_t(v)) ? json(int64_t(v)) : json(v); };
  json game = {{"variant", s.variant}, {"bb", num(s.big_blind)}, {"rake", {{"pct", 0}, {"cap", nullptr}}}, {"chip_unit", 1}};
  if (pl || s.variant != "nlhe") game["limit"] = s.limit;
  json tree = {
      {"kind", "sizes"},
      {"syntax", "pio"},
      {"sizes", sizes},
      {"add_allin_spr", pl ? json(0) : json(1.5)},
      {"force_allin_spr", pl ? json(0) : json(0.15)},
      {"merging", 0.1},
      {"allin_threshold_pct_stack", nullptr},
      {"add_allin", nullptr},
      {"raise_cap", pl ? json::array({2, 2, 2}) : json(nullptr)},
      {"cap_mode", pl ? "max" : "nl"},
      {"dont_3bet", false},
      {"force_flop", "none"},
      {"min_bet", nullptr},
      {"one_size_after_raise", nullptr},
      {"edits", json::array()}};
  json j = {
      {"schema", "gs.spot/2"},
      {"game", std::move(game)},
      // Seats in postflop action order: OOP first (spot_v2.md §3).
      {"seats", json::array({{{"id", s.oop_id}, {"stack", num(s.stack)}, {"committed", num(s.pot / 2)}, {"range", s.oop_range}},
                             {{"id", s.ip_id}, {"stack", num(s.stack)}, {"committed", num(s.pot / 2)}, {"range", s.ip_range}}})},
      {"start",
       {{"street", cards >= 3 && cards <= 5 ? kStreet[cards - 3] : "flop"},
        {"board", board},
        {"pot", num(s.pot)}}},
      {"tree", std::move(tree)},
  };
  return j.dump();
}

SpotDocument default_plo_spot_document() {
  SpotDocument d;
  d.name = "PLO4 Kh7d2c9s";
  d.spot_json = builtin_spot_json(plo_builtin_setups().front(), "Kh7d2c9s");
  SpotDocument::Engine e;
  e.engine_id = "hu_postflop_omaha";
  e.options_json = "{}";
  d.engine = e;
  gs::api::Targets t;
  t.target_metric = 0.5;
  t.max_iterations = 400;
  d.targets = t;
  return d;
}

std::optional<std::string> apply_setup_template(const std::string& spot_json, const SetupTemplate& t,
                                                std::string* error) {
  if (!t.builtin) {
    gs::api::Status st;
    const auto d = load_spot_document(t.file, &st);
    if (!d) {
      if (error) *error = st.message.empty() ? "cannot read " + t.file.filename().string() : st.message;
      return std::nullopt;
    }
    return d->spot_json;
  }
  const BuiltinSetup* b = nullptr;
  for (const auto& s : builtin_setups())
    if ("builtin:" + s.id == t.id) b = &s;
  for (const auto& s : plo_builtin_setups())
    if ("builtin:" + s.id == t.id) b = &s;
  if (!b) {
    if (error) *error = "unknown template " + t.id;
    return std::nullopt;
  }
  // The current board and rake stay (the user picked the situation for the board they set up).
  const json cur = json::parse(spot_json, nullptr, false);
  std::string board = is_omaha_variant(b->variant) ? "Kh7d2c9s" : "QsJh2h";
  if (cur.is_object() && cur.contains("start") && cur["start"].is_object()) {
    const std::string b0 = cur["start"].value("board", std::string());
    if (!b0.empty()) board = b0;
  }
  json j = json::parse(builtin_spot_json(*b, board));
  if (cur.is_object() && cur.contains("game") && cur["game"].is_object()) {
    if (cur["game"].contains("rake")) j["game"]["rake"] = cur["game"]["rake"];
    // Keep Omaha sub-variant (e.g. plo5) when applying a PLO preset to an Omaha spot.
    if (is_omaha_variant(b->variant) && cur["game"].contains("variant") && cur["game"]["variant"].is_string()) {
      const std::string cur_v = cur["game"]["variant"].get<std::string>();
      if (is_omaha_variant(cur_v)) j["game"]["variant"] = cur_v;
    }
  }
  return j.dump();
}

}  // namespace gs::app
