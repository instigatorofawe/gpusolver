#include "app/spot_templates.hpp"

#include <nlohmann/json.hpp>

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
       {{"33, 75", ""}, {"75", "3x"}, {"75, a", "3x"}}},
  };
  return k;
}

std::vector<SetupTemplate> setup_templates(const std::vector<SpotTemplate>& files) {
  std::vector<SetupTemplate> v;
  for (const auto& b : builtin_setups()) v.push_back({"builtin:" + b.id, b.title, {}, true});
  for (const auto& f : files) v.push_back({"file:" + f.id, f.title, f.path, false});
  return v;
}

std::string builtin_spot_json(const BuiltinSetup& s, const std::string& board) {
  static constexpr const char* kStreet[] = {"flop", "turn", "river"};
  const size_t cards = board.size() / 2;
  json sizes = json::object();
  for (int st = 0; st < 3; ++st) {
    json a = json::array();
    for (const std::string& seat : {s.oop_id, s.ip_id})
      a.push_back({{"seat", seat}, {"bet", s.sizes[st][0]}, {"raise", s.sizes[st][1]}});
    sizes[kStreet[st]] = a;
  }
  sizes["donk"] = {{"turn", ""}, {"river", ""}};
  const auto num = [](double v) { return v == double(int64_t(v)) ? json(int64_t(v)) : json(v); };
  json j = {
      {"schema", "gs.spot/1"},
      {"game", {{"variant", "nlhe"}, {"bb", num(s.big_blind)}, {"ante", 0}, {"rake", {{"pct", 0}, {"cap", nullptr}}}, {"chip_unit", 1}}},
      {"players", json::array({{{"id", s.oop_id}, {"role", "OOP"}, {"stack", num(s.stack)}},
                               {{"id", s.ip_id}, {"role", "IP"}, {"stack", num(s.stack)}}})},
      {"start",
       {{"street", cards >= 3 && cards <= 5 ? kStreet[cards - 3] : "flop"},
        {"board", board},
        {"pot", num(s.pot)},
        {"in_hand", json::array({s.oop_id, s.ip_id})},
        {"to_act", s.oop_id},
        {"committed", {{s.oop_id, num(s.pot / 2)}, {s.ip_id, num(s.pot / 2)}}}}},
      {"ranges", {{s.oop_id, s.oop_range}, {s.ip_id, s.ip_range}}},
      {"tree",
       {{"kind", "sizes"},
        {"syntax", "pio"},
        {"sizes", sizes},
        {"add_allin_spr", 1.5},
        {"force_allin_spr", 0.15},
        {"merging", 0.1},
        {"allin_threshold_pct_stack", nullptr},
        {"add_allin", nullptr},
        {"raise_cap", nullptr},
        {"cap_mode", "nl"},
        {"dont_3bet", false},
        {"force_flop", "none"},
        {"min_bet", nullptr},
        {"one_size_after_raise", nullptr},
        {"edits", json::array()}}},
  };
  return j.dump();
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
  if (!b) {
    if (error) *error = "unknown template " + t.id;
    return std::nullopt;
  }
  // The current board and rake stay (the user picked the situation for the board they set up).
  const json cur = json::parse(spot_json, nullptr, false);
  std::string board = "QsJh2h";
  if (cur.is_object() && cur.contains("start") && cur["start"].is_object()) {
    const std::string b0 = cur["start"].value("board", std::string());
    if (!b0.empty()) board = b0;
  }
  json j = json::parse(builtin_spot_json(*b, board));
  if (cur.is_object() && cur.contains("game") && cur["game"].is_object() && cur["game"].contains("rake"))
    j["game"]["rake"] = cur["game"]["rake"];
  return j.dump();
}

}  // namespace gs::app
