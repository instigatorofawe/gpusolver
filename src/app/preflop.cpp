#include "app/preflop.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/rake_library.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

constexpr int64_t kBb = 100;  // chips per big blind of every preflop preset (spot_v2.md §4: integer chips)

// Type-checked reads of optional members (json::value() throws type_error for a member of another type and for a
// null object). A null member counts as absent, as in the spot reader (spot.cpp).
const json* member_of(const json& o, const char* k) {
  if (!o.is_object()) return nullptr;
  const auto it = o.find(k);
  return it == o.end() || it->is_null() ? nullptr : &*it;
}
std::string str_of(const json& o, const char* k, const std::string& fallback = {}) {
  const json* v = member_of(o, k);
  return v && v->is_string() ? v->get<std::string>() : fallback;
}
bool bool_of(const json& o, const char* k, bool fallback) {
  const json* v = member_of(o, k);
  return v && v->is_boolean() ? v->get<bool>() : fallback;
}
double number_of(const json& o, const char* k, double fallback) {
  const json* v = member_of(o, k);
  return v && v->is_number() ? v->get<double>() : fallback;
}
// The object (or array) member `k`, else an empty one.
json object_of(const json& o, const char* k) {
  const json* v = member_of(o, k);
  return v && v->is_object() ? *v : json::object();
}
json array_of(const json& o, const char* k) {
  const json* v = member_of(o, k);
  return v && v->is_array() ? *v : json::array();
}

// The spot object of a gs.spot/2 text or of the "spot" of a gs.spotdoc/2; discarded json when neither.
json spot_object(std::string_view text) {
  json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return json(json::value_t::discarded);
  if (const auto sp = j.find("spot"); sp != j.end() && sp->is_object()) return *sp;
  return j;
}

bool spot_is_preflop(const json& s) {
  if (!s.is_object() || str_of(s, "schema") != "gs.spot/2") return false;
  const auto st = s.find("start");
  const auto tr = s.find("tree");
  const json* street = nullptr;
  if (st != s.end() && st->is_object())
    if (const auto it = st->find("street"); it != st->end() && it->is_string()) street = &*it;
  if (street) return *street == "preflop";
  return tr != s.end() && str_of(*tr, "kind") == "rules";
}

json rule(json when, std::vector<std::string> allow, std::vector<std::string> raise = {}) {
  json r = json::object();
  if (!when.empty()) r["when"] = std::move(when);
  r["allow"] = std::move(allow);
  if (!raise.empty()) r["raise"] = std::move(raise);
  return r;
}

const std::vector<std::string> kRaiseAllin = {"fold", "call", "raise", "allin"};
const std::vector<std::string> kRaiseMax = {"fold", "call", "raise", "max"};

// The standard profile's rule list (MC20b; docs/design/mc20b.md §2). First match wins, so the narrower rules
// (per-position opens, squeeze, cold 4-bet) come before the general ones. Equal SB and BB 3-bets are one rule
// {level 1, position [SB, BB]} and equal 4-bets one rule {level 2}: with the optional fields empty this is
// spot_v2.md §5.7's seven-rule profile (schemas/examples/v2/6max_100bb.ispot), so those spots read back as the
// standard profile. With open limps the seats facing a limp get their own rule (iso-raise, kIsoRaise) after the
// big blind's. Per-position opens of positions the seat count does not have are left out.
// MC21b: with `keys`, the setup fields each rule is generated from (PreflopSizes members: "open", "open_at:UTG",
// "sb_open", "bb_vs_limp", "iso_raise", "squeeze", "threebet_sb", "threebet_bb", "threebet_ip", "cold_fourbet",
// "fourbet_ip", "fourbet_oop"; none for the catch-all), parallel to the list.
// PL7a: under pot_limit, "max" replaces "allin" (PL3r).
json standard_rules(const PreflopSizes& z, bool open_limps, int seats,
                    std::vector<std::vector<std::string>>* keys = nullptr, bool pot_limit = false) {
  json rules = json::array();
  auto add = [&](json r, std::vector<std::string> k) {
    rules.push_back(std::move(r));
    if (keys) keys->push_back(std::move(k));
  };
  const std::vector<std::string>& raise_max = pot_limit ? kRaiseMax : kRaiseAllin;
  const std::vector<std::string> open_allow =
      open_limps ? std::vector<std::string>{"fold", "call", "raise"} : std::vector<std::string>{"fold", "raise"};
  add(rule({{"facing", "unopened"}, {"position", {"SB"}}}, {"fold", "call", "raise"}, split_sizes(z.sb_open)),
      {"sb_open"});
  for (const std::string& pos : open_positions(seats))
    if (const auto it = z.open_at.find(pos); it != z.open_at.end() && !split_sizes(it->second).empty())
      add(rule({{"facing", "unopened"}, {"position", {pos}}}, open_allow, split_sizes(it->second)), {"open_at:" + pos});
  add(rule({{"facing", "unopened"}}, open_allow, split_sizes(z.open)), {"open"});
  add(rule({{"facing", "limp"}, {"position", {"BB"}}}, {"check", "raise"}, split_sizes(z.bb_vs_limp)), {"bb_vs_limp"});
  if (open_limps) add(rule({{"facing", "limp"}}, raise_max, {std::string(kIsoRaise)}), {"iso_raise"});
  if (!split_sizes(z.squeeze).empty())
    add(rule({{"level", 1}, {"callers_gte", 1}}, raise_max, split_sizes(z.squeeze)), {"squeeze"});
  if (split_sizes(z.threebet_sb) == split_sizes(z.threebet_bb)) {
    add(rule({{"level", 1}, {"position", {"SB", "BB"}}}, raise_max, split_sizes(z.threebet_sb)),
        {"threebet_sb", "threebet_bb"});
  } else {
    add(rule({{"level", 1}, {"position", {"SB"}}}, raise_max, split_sizes(z.threebet_sb)), {"threebet_sb"});
    add(rule({{"level", 1}, {"position", {"BB"}}}, raise_max, split_sizes(z.threebet_bb)), {"threebet_bb"});
  }
  add(rule({{"level", 1}}, raise_max, split_sizes(z.threebet_ip)), {"threebet_ip"});
  if (!split_sizes(z.cold_fourbet).empty())
    add(rule({{"level", 2}, {"in_pot_after_gte", 3}}, raise_max, split_sizes(z.cold_fourbet)), {"cold_fourbet"});
  if (split_sizes(z.fourbet_ip) == split_sizes(z.fourbet_oop)) {
    add(rule({{"level", 2}}, raise_max, split_sizes(z.fourbet_ip)), {"fourbet_ip", "fourbet_oop"});
  } else {
    add(rule({{"level", 2}, {"ip_vs_aggressor", true}}, raise_max, split_sizes(z.fourbet_ip)), {"fourbet_ip"});
    add(rule({{"level", 2}, {"ip_vs_aggressor", false}}, raise_max, split_sizes(z.fourbet_oop)), {"fourbet_oop"});
  }
  add(rule(json::object(), {"fold", "call", pot_limit ? "max" : "allin"}), {});
  return rules;
}

// The sizes a standard rule list was generated from: each rule's `when` names its field (the inverse of
// standard_rules, loose on purpose: the caller regenerates the list from them and compares). nullopt when a rule
// has a `when` no field writes or sizes the fields cannot hold (chips "250c", a size list too long, not text).
std::optional<PreflopSizes> sizes_of_rules(const json& rules, int seats) {
  if (!rules.is_array()) return std::nullopt;
  PreflopSizes z;
  z.open_at.clear();
  z.squeeze.clear();
  z.cold_fourbet.clear();
  std::string* targets[2] = {nullptr, nullptr};
  const std::vector<std::string> positions = open_positions(seats);
  for (const json& r : rules) {
    if (!r.is_object()) return std::nullopt;
    const json w = r.contains("when") ? r["when"] : json::object();
    targets[0] = targets[1] = nullptr;
    auto when_is = [&](const json& t) { return w == t; };
    if (when_is(json::object())) continue;  // the catch-all: no sizes
    if (when_is({{"facing", "unopened"}, {"position", {"SB"}}})) {
      targets[0] = &z.sb_open;
    } else if (when_is({{"facing", "unopened"}})) {
      targets[0] = &z.open;
    } else if (when_is({{"facing", "limp"}, {"position", {"BB"}}})) {
      targets[0] = &z.bb_vs_limp;
    } else if (when_is({{"facing", "limp"}})) {
      continue;  // the iso-raise rule of open limps (fixed sizes; the comparison checks them)
    } else if (when_is({{"level", 1}, {"callers_gte", 1}})) {
      targets[0] = &z.squeeze;
    } else if (when_is({{"level", 1}, {"position", {"SB", "BB"}}})) {
      targets[0] = &z.threebet_sb, targets[1] = &z.threebet_bb;
    } else if (when_is({{"level", 1}, {"position", {"SB"}}})) {
      targets[0] = &z.threebet_sb;
    } else if (when_is({{"level", 1}, {"position", {"BB"}}})) {
      targets[0] = &z.threebet_bb;
    } else if (when_is({{"level", 1}})) {
      targets[0] = &z.threebet_ip;
    } else if (when_is({{"level", 2}, {"in_pot_after_gte", 3}})) {
      targets[0] = &z.cold_fourbet;
    } else if (when_is({{"level", 2}, {"ip_vs_aggressor", true}})) {
      targets[0] = &z.fourbet_ip;
    } else if (when_is({{"level", 2}, {"ip_vs_aggressor", false}})) {
      targets[0] = &z.fourbet_oop;
    } else if (when_is({{"level", 2}})) {
      targets[0] = &z.fourbet_ip, targets[1] = &z.fourbet_oop;
    } else if (w.is_object() && w.size() == 2 && w.contains("facing") && w["facing"] == "unopened" &&
               w.contains("position") && w["position"].is_array() && w["position"].size() == 1 &&
               w["position"][0].is_string() &&
               std::find(positions.begin(), positions.end(), w["position"][0].get<std::string>()) != positions.end()) {
      targets[0] = &z.open_at[w["position"][0].get<std::string>()];
    } else {
      return std::nullopt;
    }
    const auto it = r.find("raise");
    if (it == r.end() || !it->is_array() || it->empty() || it->size() > size_t(kMaxPreflopSizes)) return std::nullopt;
    std::string text;
    for (const json& x : *it) {
      if (!x.is_string() || !check_size(x.get<std::string>()).empty() ||
          x.get<std::string>().find(',') != std::string::npos)
        return std::nullopt;
      text += (text.empty() ? "" : ", ") + x.get<std::string>();
    }
    for (std::string* t : targets)
      if (t) *t = text;
  }
  return z;
}

json pushfold_rules(bool pot_limit = false) {
  json rules = json::array();
  rules.push_back(rule(json::object(), {"fold", pot_limit ? "max" : "allin"}));
  return rules;
}

// A rake preset's cap in chips at `bb` chips per big blind (integer chips, spot_v2.md §4): 4bb or 0.6bb.
int64_t rake_cap_chips(RakePreset r, double bb) {
  return std::llround((r == RakePreset::kLow ? 4.0 : 0.6) * bb);
}

json rake_json(RakePreset r, double bb) {
  switch (r) {
    case RakePreset::kLow:
    case RakePreset::kHigh:
      return {{"pct", 5}, {"cap", rake_cap_chips(r, bb)}};
    default:
      return {{"pct", 0}};
  }
}

// The canonical position names with equal stacks, as preflop_spot_json writes them.
json plain_seats_json(int n, double stack_bb, double bb) {
  const auto names = position_names(n);
  const int64_t stack = std::max<int64_t>(1, int64_t(std::llround(stack_bb * bb)));
  json seats = json::array();
  for (int i = 0; i < n; ++i) seats.push_back({{"id", names[size_t(i)]}, {"stack", stack}});
  return seats;
}

// The rule list of a profile (kCustom: none; the caller keeps the spot's).
json profile_rules(const PreflopSetup& s) {
  const bool pl = s.limit == "pl";
  return s.profile == PreflopProfile::kPushFold ? pushfold_rules(pl)
                                                : standard_rules(s.sizes, s.open_limps, s.seats, nullptr, pl);
}

// tree.capped_raises "rules" is written for sized raises only (push / fold has none: no member, as before MC20a).
bool writes_capped_rules(const PreflopSetup& s) { return s.capped_rules && s.profile != PreflopProfile::kPushFold; }

std::string trim_number(double v) {
  std::string s = NumberFormat::fixed(v, 2);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = s.back() == '.';
    s.pop_back();
    if (dot) break;
  }
  return s;
}

// The registry's engines, read once (the table is fixed for the life of the process).
const gs::api::EngineInfoVec& listed_engines() {
  static const gs::api::EngineInfoVec kEngines = gs::api::engines();
  return kEngines;
}

}  // namespace

// ---- Spot shape and engines -------------------------------------------------------------------------------

bool is_omaha_variant(std::string_view variant) {
  return variant == "plo4" || variant == "plo5" || variant == "plo6";
}

std::string spot_variant(std::string_view text) {
  const json s = spot_object(text);
  if (!s.is_object()) return "nlhe";
  const json game = object_of(s, "game");
  return str_of(game, "variant", "nlhe");
}

std::string spot_limit(std::string_view text) {
  const json s = spot_object(text);
  if (!s.is_object()) return "nl";
  const json game = object_of(s, "game");
  const std::string def = is_omaha_variant(str_of(game, "variant", "nlhe")) ? "pl" : "nl";
  return str_of(game, "limit", def);
}

bool is_omaha_spot(std::string_view text) { return is_omaha_variant(spot_variant(text)); }

std::string variant_display_name(std::string_view variant) {
  if (variant == "plo4") return "PLO4";
  if (variant == "plo5") return "PLO5";
  if (variant == "plo6") return "PLO6";
  if (variant == "nlhe") return "NLHE";
  std::string s(variant);
  for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

bool is_preflop_spot(std::string_view text) { return spot_is_preflop(spot_object(text)); }

int spot_seat_count(std::string_view text) {
  const json s = spot_object(text);
  if (!s.is_object()) return 0;
  const auto seats = s.find("seats");
  return seats != s.end() && seats->is_array() ? int(seats->size()) : 0;
}

double spot_big_blind(std::string_view text) {
  const json s = spot_object(text);
  if (!s.is_object()) return double(kBb);
  const auto g = s.find("game");
  if (g == s.end() || !g->is_object()) return double(kBb);
  const auto b = g->find("bb");
  return b != g->end() && b->is_number() && b->get<double>() > 0 ? b->get<double>() : double(kBb);
}

bool is_stub_engine(std::string_view id) {
  return id.find("_stub") != std::string_view::npos || id.find("_fixtures") != std::string_view::npos;
}

bool engine_listed(std::string_view engine_id) {
  for (const auto& e : listed_engines())
    if (e.id == engine_id) return true;
  return false;
}

std::string default_preflop_engine(std::string_view hu) {
  if (is_stub_engine(hu)) return "nlhe_mccfr_stub";
  if (hu.starts_with("nlhe_mccfr") || hu == "pushfold_exact") return std::string(hu);
  return engine_listed("nlhe_mccfr") ? "nlhe_mccfr" : "nlhe_mccfr_stub";
}

std::vector<gs::api::Diagnostic> preflop_diagnostics(const std::string& spot_json) {
  std::vector<gs::api::Diagnostic> out;
  for (auto& d : gs::api::check_spot(spot_json).diagnostics) {
    if (d.pointer.ends_with("/start/street") && d.message.starts_with("a preflop-rooted spot needs an MCCFR engine"))
      continue;
    out.push_back(std::move(d));
  }
  return out;
}

// ---- Positions ----------------------------------------------------------------------------------------------

std::vector<std::string> position_names(int n) {
  if (n <= 0) return {};
  if (n == 1) return {"BTN"};
  if (n == 2) return {"BB", "SB"};
  // Non-blind seats (spot_v2.md §3): up to three get the late names BTN, CO, HJ from the button back; from
  // four on the earliest is UTG (then UTG+1, ...) and at most four late names are used (6-max: UTG, HJ, CO,
  // BTN; 7: UTG, LJ, HJ, CO, BTN; 10: UTG .. UTG+3, LJ, HJ, CO, BTN).
  static const char* kLate[] = {"BTN", "CO", "HJ", "LJ"};
  const int rest = n - 2;
  std::vector<std::string> nonblind(static_cast<size_t>(rest));
  if (rest <= 3) {
    for (int i = 0; i < rest; ++i) nonblind[size_t(rest - 1 - i)] = kLate[i];
  } else {
    const int named = std::min(rest - 1, 4);  // the late names in use
    for (int i = 0; i < named; ++i) nonblind[size_t(rest - 1 - i)] = kLate[i];
    const int early = rest - named;           // UTG, UTG+1, ...
    for (int i = 0; i < early; ++i) nonblind[size_t(i)] = i == 0 ? "UTG" : "UTG+" + std::to_string(i);
  }
  std::vector<std::string> out = {"SB", "BB"};
  out.insert(out.end(), nonblind.begin(), nonblind.end());
  return out;
}

std::vector<int> preflop_order(int n) {
  std::vector<int> o;
  if (n <= 0) return o;
  if (n == 2) return {1, 0};
  for (int s = 2; s < n; ++s) o.push_back(s);
  o.push_back(0);
  if (n > 1) o.push_back(1);
  return o;
}

// ---- Presets ------------------------------------------------------------------------------------------------

std::string_view rake_preset_title(RakePreset r) {
  switch (r) {
    case RakePreset::kNone:
      return "None (rake-free)";
    case RakePreset::kLow:
      return "5%, cap 4bb (50NL)";
    case RakePreset::kHigh:
      return "5%, cap 0.6bb (500NL)";
    case RakePreset::kCustom:
      return "As in the spot file";
  }
  return "";
}

std::string PreflopSetup::title() const {
  std::string t;
  if (is_omaha_variant(variant)) t += variant_display_name(variant) + " ";
  t += seats == 2 ? "Heads-up" : seats == 3 ? "3-handed" : std::to_string(seats) + "-max";
  if (profile == PreflopProfile::kPushFold) t += " push/fold";
  t += " " + (equal_stacks ? trim_number(stack_bb) + "bb" : std::string("mixed stacks"));
  if (is_omaha_variant(variant) || limit == "pl") t += limit == "pl" ? ", pot-limit" : ", no-limit";
  if (profile == PreflopProfile::kCustom) t += ", custom rules";
  if (postflop) t += ", with postflop";
  if (rake == RakePreset::kNone) {
    t += ", rake-free";
  } else if (rake == RakePreset::kCustom) {
    // UA5: a structure from the library (or the file's own rake) in words.
    const std::optional<RakeStructure> r = rake_from_json(custom_rake_json, bb);
    t += ", rake " + (r ? rake_summary(*r) : std::string(rake_preset_title(rake)));
  } else {
    t += ", rake " + std::string(rake_preset_title(rake));
  }
  return t;
}

std::string default_postflop_json(bool pot_limit) {
  static const std::string kNlMenu = [] {
    auto sizes = [](const char* bet) {
      return json::array({{{"role", "OOP"}, {"bet", bet}, {"raise", "3x"}}, {{"role", "IP"}, {"bet", bet}, {"raise", "3x"}}});
    };
    json tree = {{"kind", "sizes"},
                 {"syntax", "pio"},
                 {"sizes", {{"flop", sizes("33,75")}, {"turn", sizes("50,100")}, {"river", sizes("50,100")}}},
                 {"allin_threshold_pct_stack", 67},
                 {"add_allin", {{"max_pot_pct", nullptr}}},
                 {"raise_cap", {2, 2, 2}},
                 {"cap_mode", "nl"}};
    json rule = {{"when", {{"pot_type", {"limped", "srp", "3bp", "4bp"}}, {"players", 2}}}, {"tree", std::move(tree)}};
    return json::array({std::move(rule)}).dump();
  }();
  static const std::string kPlMenu = [] {
    auto sizes = [](const char* bet) {
      return json::array({{{"role", "OOP"}, {"bet", bet}, {"raise", "pot"}}, {{"role", "IP"}, {"bet", bet}, {"raise", "pot"}}});
    };
    json tree = {{"kind", "sizes"},
                 {"syntax", "pio"},
                 {"sizes", {{"flop", sizes("33%, pot")}, {"turn", sizes("50%, pot")}, {"river", sizes("50%, pot")}}},
                 {"raise_cap", {2, 2, 2}},
                 {"cap_mode", "max"}};
    json rule = {{"when", {{"pot_type", {"limped", "srp", "3bp", "4bp"}}, {"players", 2}}}, {"tree", std::move(tree)}};
    return json::array({std::move(rule)}).dump();
  }();
  return pot_limit ? kPlMenu : kNlMenu;
}

std::string with_blueprint_options(std::string_view options_json, bool on) {
  json o = json::parse(options_json.empty() ? std::string_view("{}") : options_json, nullptr, false);
  if (!o.is_object()) o = json::object();
  if (on) {
    if (!o.contains("abstraction"))
      o["abstraction"] = {{"fingerprint", kDefaultAbstraction},
                          {"file_hint", std::string(kDefaultAbstraction).substr(7) + ".gsabs"}};
    if (!o.contains("buckets")) o["buckets"] = {{"flop", 1000}, {"turn", 1000}, {"river", 1000}};
  } else {
    o.erase("abstraction");
    o.erase("buckets");
  }
  return o.dump();
}

std::string preflop_spot_json(const PreflopSetup& s) {
  const int n = std::clamp(s.seats, 2, 10);
  const bool pl = s.limit == "pl";
  json seats = plain_seats_json(n, s.stack_bb, double(kBb));
  json game = {{"variant", s.variant.empty() ? "nlhe" : s.variant},
               {"chip_unit", 1},
               {"bb", kBb},
               {"sb", kBb / 2},
               {"ante", {{"mode", "none"}}}};
  if (s.variant != "nlhe" || pl) game["limit"] = pl ? "pl" : "nl";
  if (!s.ante_json.empty()) {
    const json a = json::parse(s.ante_json, nullptr, false);
    if (a.is_object()) game["ante"] = a;
  }
  game["rake"] = rake_json(s.rake, double(kBb));
  if (s.rake == RakePreset::kCustom && !s.custom_rake_json.empty()) {
    const json r = json::parse(s.custom_rake_json, nullptr, false);
    if (r.is_object()) game["rake"] = r;
  }
  json tree = {{"kind", "rules"}, {"max_postflop_players", s.max_postflop_players}};
  if (s.open_limps) tree["open_limps"] = true;
  if (writes_capped_rules(s)) tree["capped_raises"] = "rules";  // MC20b; absent = "allin" (MC20a)
  json rules = profile_rules(s);
  if (s.profile == PreflopProfile::kCustom) {
    const json r = json::parse(s.custom_rules_json, nullptr, false);
    if (r.is_array()) rules = r;
  }
  tree["preflop"] = std::move(rules);
  if (s.postflop && s.profile != PreflopProfile::kPushFold) {
    json pf = json::parse(s.custom_postflop_json.empty() ? default_postflop_json(pl) : s.custom_postflop_json, nullptr, false);
    tree["postflop"] = pf.is_array() ? pf : json::parse(default_postflop_json(pl));
  }
  json spot = {{"schema", "gs.spot/2"}, {"game", std::move(game)}, {"seats", std::move(seats)},
               {"start", {{"street", "preflop"}}}, {"tree", std::move(tree)}};
  return spot.dump();
}

std::optional<std::string> patch_preflop_spot(std::string_view text, const PreflopSetup& to) {
  using ojson = nlohmann::ordered_json;
  const std::optional<PreflopSetup> from = preflop_setup_from_spot(text);
  if (!from) return std::nullopt;
  ojson doc = ojson::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return std::nullopt;
  ojson* spot = &doc;
  if (const auto sp = doc.find("spot"); sp != doc.end() && sp->is_object()) spot = &*sp;
  const double bb = from->bb;
  // Seats: the count (plain seats only, standard or push/fold rules), else the equal stacks' depth.
  if (to.seats != from->seats) {
    if (!from->plain_seats || to.profile == PreflopProfile::kCustom || to.seats < 2 || to.seats > 10)
      return std::nullopt;
    (*spot)["seats"] = ojson::parse(plain_seats_json(to.seats, to.stack_bb, bb).dump());
  } else if (to.stack_bb != from->stack_bb) {
    if (!from->equal_stacks) return std::nullopt;
    const int64_t stack = std::max<int64_t>(1, int64_t(std::llround(to.stack_bb * bb)));
    for (auto& seat : (*spot)["seats"])
      if (seat.is_object()) seat["stack"] = stack;
  }
  // Rake: a preset replaces game.rake (in the spot's chips); "as in the file" keeps it; UA5: a custom rake given as
  // JSON (a structure of the rake library, already in the spot's chips) replaces it.
  if (to.rake != from->rake && to.rake != RakePreset::kCustom) {
    ojson& game = (*spot)["game"];
    if (!game.is_object()) return std::nullopt;
    game["rake"] = ojson::parse(rake_json(to.rake, bb).dump());
  } else if (to.rake == RakePreset::kCustom && !to.custom_rake_json.empty() &&
             (from->rake != RakePreset::kCustom || to.custom_rake_json != from->custom_rake_json)) {
    ojson& game = (*spot)["game"];
    const ojson r = ojson::parse(to.custom_rake_json, nullptr, false);
    if (!game.is_object() || !r.is_object()) return std::nullopt;
    game["rake"] = r;
  }
  // The rules tree: the profile's list (a custom list stays), open limps and max postflop players as settings.
  ojson& tree = (*spot)["tree"];
  if (!tree.is_object()) return std::nullopt;
  if (to.max_postflop_players != from->max_postflop_players) {
    tree["max_postflop_players"] = to.max_postflop_players;
  }
  if (to.open_limps != from->open_limps) {
    if (to.open_limps)
      tree["open_limps"] = true;
    else
      tree.erase("open_limps");
  }
  // The abstracted postflop (MC7b): on adds the default menu, off removes tree.postflop (a push/fold tree has
  // none); a menu from the file stays as it is while it stays on.
  const bool postflop = to.postflop && to.profile != PreflopProfile::kPushFold;
  if (postflop != from->postflop) {
    if (postflop)
      tree["postflop"] = ojson::parse(default_postflop_json(to.limit == "pl"));
    else
      tree.erase("postflop");
  }
  // PL7a: game.limit / game.variant changes (same family only).
  if (to.limit != from->limit) {
    ojson& game = (*spot)["game"];
    if (!game.is_object()) return std::nullopt;
    game["limit"] = to.limit;
  }
  if (to.variant != from->variant && is_omaha_variant(to.variant) == is_omaha_variant(from->variant)) {
    ojson& game = (*spot)["game"];
    if (!game.is_object()) return std::nullopt;
    game["variant"] = to.variant;
  }
  // MC20b: tree.capped_raises, written as "rules" or removed (absent = "allin", the spot key of before MC20a); a
  // file's explicit "allin" stays while the setting does not change.
  if (writes_capped_rules(to) != writes_capped_rules(*from)) {
    if (writes_capped_rules(to))
      tree["capped_raises"] = "rules";
    else
      tree.erase("capped_raises");
  }
  // The seat count rewrites a standard list too: per-position opens of positions it no longer has go.
  const bool rules_change = to.profile != from->profile || to.sizes != from->sizes ||
                            to.open_limps != from->open_limps || to.limit != from->limit ||
                            (to.seats != from->seats && to.profile == PreflopProfile::kStandard);
  if (rules_change && to.profile != PreflopProfile::kCustom)
    tree["preflop"] = ojson::parse(profile_rules(to).dump());
  return doc.dump();
}

// One rule of the rules tree in words ("Unopened, SB: fold, call, raise 3bb"; "Facing a 3-bet, in position: ...").
// The predicates in a fixed order: the situation (facing, level), then callers, players, position relative to the
// aggressor, the positions, then any other in JSON.
std::string preflop_rule_text(std::string_view rule_json, bool pot_limit) {
  const json r = json::parse(rule_json, nullptr, /*allow_exceptions=*/false);
  std::string when;
  auto add = [&](const std::string& t) { when += (when.empty() ? "" : ", ") + t; };
  if (!r.is_object()) return r.dump();
  const json w = r.contains("when") ? r["when"] : json::object();
  if (w.is_object()) {
    static const char* kOrder[] = {"facing", "level", "callers_gte", "in_pot_after_gte", "ip_vs_aggressor",
                                   "position", "seat"};
    auto text = [](const std::string& k, const json& v) -> std::string {
      if (k == "facing" && v.is_string()) {
        const std::string f = v;
        return f == "unopened" ? "Unopened" : f == "limp" ? "Facing a limp" : f == "raise" ? "Facing a raise"
                                                                          : f == "allin" ? "Facing an all-in" : f;
      }
      if (k == "level" && v.is_number_integer()) {
        static const char* kLevel[] = {"Unopened", "Facing an open", "Facing a 3-bet", "Facing a 4-bet"};
        const int l = v.get<int>();
        return l >= 0 && l < 4 ? kLevel[l] : "Facing a " + std::to_string(l + 1) + "-bet";
      }
      if (k == "callers_gte" && v.is_number_integer())  // MC20b: the squeeze rule
        return v.get<int>() == 1 ? "a caller or more" : std::to_string(v.get<int>()) + " callers or more";
      if (k == "in_pot_after_gte" && v.is_number_integer())  // MC20b: the cold 4-bet rule
        return v.get<int>() == 3 ? "a third player in" : std::to_string(v.get<int>()) + " players in or more";
      if (k == "ip_vs_aggressor" && v.is_boolean()) return v.get<bool>() ? "in position" : "out of position";
      if ((k == "position" || k == "seat") && v.is_array()) {
        std::string p;
        for (const auto& x : v)
          if (x.is_string()) p += (p.empty() ? "" : " / ") + x.get<std::string>();
        return p;
      }
      return k + " " + v.dump();
    };
    for (const char* k : kOrder)
      if (w.contains(k)) add(text(k, w[k]));
    for (const auto& [k, v] : w.items())
      if (std::find_if(std::begin(kOrder), std::end(kOrder), [&](const char* x) { return k == x; }) == std::end(kOrder))
        add(text(k, v));
  }
  std::string allow;
  const json a = r.contains("allow") && r["allow"].is_array() ? r["allow"] : json::array();
  for (const auto& x : a) {
    if (!x.is_string()) continue;
    std::string t = x;
    if (t == "raise") {
      std::string sizes;
      for (const auto& z : r.contains("raise") && r["raise"].is_array() ? r["raise"] : json::array())
        if (z.is_string()) sizes += (sizes.empty() ? "" : " / ") + z.get<std::string>();
      if (!sizes.empty()) t += " " + sizes;
    } else if (t == "allin" || t == "max") {
      // "max" is the largest legal raise (spot_v2.md §5.4): "all-in" under no-limit, "pot (max)" under pot-limit.
      t = pot_limit ? "pot (max)" : "all-in";
    }
    allow += (allow.empty() ? "" : ", ") + t;
  }
  return (when.empty() ? std::string("Otherwise") : when) + ": " + allow;
}

std::vector<std::vector<std::string>> standard_rule_keys(const PreflopSetup& s) {
  std::vector<std::vector<std::string>> keys;
  if (s.profile == PreflopProfile::kStandard) standard_rules(s.sizes, s.open_limps, s.seats, &keys, s.limit == "pl");
  return keys;
}

std::vector<std::string> spot_tree_edits(std::string_view text) {
  std::vector<std::string> out;
  const json s = spot_object(text);
  const json tree = object_of(s, "tree");
  if (const json* ed = member_of(tree, "edits"); ed && ed->is_array())
    for (const json& e : *ed) out.push_back(e.dump());
  return out;
}

std::optional<PreflopSetup> preflop_setup_from_spot(std::string_view text) {
  const json s = spot_object(text);
  if (!spot_is_preflop(s)) return std::nullopt;
  PreflopSetup p;
  const auto seats = s.find("seats");
  if (seats == s.end() || !seats->is_array() || seats->size() < 2 || seats->size() > 10) return std::nullopt;
  p.seats = int(seats->size());
  double bb = double(kBb);
  const json game = object_of(s, "game");
  {
    p.variant = str_of(game, "variant", "nlhe");
    p.limit = str_of(game, "limit", is_omaha_variant(p.variant) ? "pl" : "nl");
    if (const auto b = game.find("bb"); b != game.end() && b->is_number() && b->get<double>() > 0) bb = b->get<double>();
    if (const auto a = game.find("ante"); a != game.end() && a->is_object() && str_of(*a, "mode", "none") != "none")
      p.ante_json = a->dump();
    if (const auto r = game.find("rake"); r != game.end() && r->is_object()) {
      const double pct = number_of(*r, "pct", 0.0);
      const auto cap = r->find("cap");
      const double capv = cap != r->end() && cap->is_number() ? cap->get<double>() : -1;
      const bool simple = !member_of(*r, "cap_tiers") && bool_of(*r, "no_flop_no_drop", true);
      if (pct == 0)
        p.rake = RakePreset::kNone;
      else if (simple && pct == 5 && capv == double(rake_cap_chips(RakePreset::kLow, bb)))
        p.rake = RakePreset::kLow;
      else if (simple && pct == 5 && capv == double(rake_cap_chips(RakePreset::kHigh, bb)))
        p.rake = RakePreset::kHigh;
      else {
        p.rake = RakePreset::kCustom;
        p.custom_rake_json = r->dump();
      }
    }
  }
  p.bb = bb;
  const auto names = position_names(p.seats);
  double first = -1;
  for (size_t i = 0; i < seats->size(); ++i) {
    const json& seat = (*seats)[i];
    const double st = seat.is_object() && seat.contains("stack") && seat["stack"].is_number() ? seat["stack"].get<double>() : 0;
    if (first < 0) first = st;
    if (st != first) p.equal_stacks = false;
    if (!seat.is_object() || seat.size() != 2 || str_of(seat, "id") != names[i])
      p.plain_seats = false;
  }
  if (!p.equal_stacks) p.plain_seats = false;
  p.stack_bb = first / bb;
  const json tree = object_of(s, "tree");
  if (const json* mp = member_of(tree, "max_postflop_players");
      mp && mp->is_number_integer() && std::abs(mp->get<int64_t>()) < 1000)
    p.max_postflop_players = int(mp->get<int64_t>());
  p.open_limps = bool_of(tree, "open_limps", false);
  const bool pl = p.limit == "pl";
  if (const auto pf = tree.find("postflop"); pf != tree.end() && pf->is_array() && !pf->empty()) {
    p.postflop = true;
    if (*pf != json::parse(default_postflop_json(pl))) p.custom_postflop_json = pf->dump();
  }
  // MC20a: absent and "allin" are the same tree (a capped seat folds or goes all-in); "rules" sizes its raises.
  p.capped_rules = str_of(tree, "capped_raises") == "rules";
  const json rules = array_of(tree, "preflop");
  // Which profile: push/fold, the standard list with its sizes read back (MC20b: any list standard_rules writes,
  // the seven-rule list of before MC20b included), else custom (kept verbatim). Sizes the tab cannot edit (chip
  // sizes "250c") and rules it does not write make the list custom.
  if (rules == pushfold_rules(pl) || (pl && rules == pushfold_rules(false))) {
    p.profile = PreflopProfile::kPushFold;
  } else if (const std::optional<PreflopSizes> z = sizes_of_rules(rules, p.seats);
             z && (rules == standard_rules(*z, p.open_limps, p.seats, nullptr, pl) ||
                   (pl && rules == standard_rules(*z, p.open_limps, p.seats, nullptr, false)))) {
    p.profile = PreflopProfile::kStandard;
    p.sizes = *z;
  } else {
    p.profile = PreflopProfile::kCustom;
    p.custom_rules_json = rules.dump();
  }
  return p;
}

SpotDocument preflop_document(const PreflopSetup& s) {
  SpotDocument d;
  d.name = s.title();
  d.spot_json = preflop_spot_json(s);
  SpotDocument::Engine e;
  e.engine_id = preferred_preflop_engine(s);
  e.options_json = "{}";  // the engine's defaults (mccfr.md §6: deterministic mode for push/fold trees)
  const bool blueprint = s.postflop && s.profile != PreflopProfile::kPushFold;
  if (blueprint && !is_omaha_variant(s.variant)) e.options_json = with_blueprint_options(e.options_json, true);
  d.engine = e;
  gs::api::Targets t;
  t.target_metric = 0;  // nlhe_mccfr: stop by time or iterations (mccfr.md §7)
  t.max_iterations = 0;
  t.max_seconds = s.profile == PreflopProfile::kPushFold ? 120 : blueprint ? 3600 : 600;
  d.targets = t;
  return d;
}

bool engine_runs_preflop(std::string_view engine_id, int seats) {
  for (const auto& e : listed_engines())
    if (e.id == engine_id) return e.caps.preflop && seats <= e.caps.max_seats;
  return false;
}

bool engine_runs_spot(std::string_view engine_id, std::string_view spot_or_doc_json) {
  if (!engine_runs_preflop(engine_id, spot_seat_count(spot_or_doc_json))) return false;
  const std::string var = spot_variant(spot_or_doc_json);
  const std::string lim = spot_limit(spot_or_doc_json);
  for (const auto& e : listed_engines()) {
    if (e.id != engine_id) continue;
    const bool var_ok = std::find(e.caps.variants.begin(), e.caps.variants.end(), var) != e.caps.variants.end();
    const bool lim_ok = std::find(e.caps.limits.begin(), e.caps.limits.end(), lim) != e.caps.limits.end();
    if (!var_ok || !lim_ok) return false;
    break;
  }
  if (engine_id != "pushfold_exact") return true;
  // MC21b (mc21.md §7.3): a spot with tree edits is not the push/fold profile, whatever its rules say.
  if (!spot_tree_edits(spot_or_doc_json).empty()) return false;
  // pushfold_exact solves push/fold trees with full ranges and no rake only (mc6.md §3): a document that names
  // it but was edited into another game (a standard profile, a rake, a range) runs on the default engine.
  const auto setup = preflop_setup_from_spot(spot_or_doc_json);
  if (!setup || setup->profile != PreflopProfile::kPushFold || setup->rake != RakePreset::kNone) return false;
  const json spot = spot_object(spot_or_doc_json);
  for (const auto& seat : spot["seats"])
    if (seat.is_object() && seat.contains("range")) return false;
  return true;
}

std::string preferred_preflop_engine(const PreflopSetup& s) {
  if (!is_omaha_variant(s.variant) && s.profile == PreflopProfile::kPushFold && s.rake == RakePreset::kNone &&
      engine_runs_preflop("pushfold_exact", s.seats))
    return "pushfold_exact";
  return "nlhe_mccfr";
}

std::string check_size(std::string_view text) {
  std::string t(text);
  while (!t.empty() && t.back() == ' ') t.pop_back();
  while (!t.empty() && t.front() == ' ') t.erase(t.begin());
  if (t.empty()) return "a size is needed, e.g. 2.5bb or 3x";
  // MC20b: an optional per-caller term, "+Mbb/caller" (M > 0; spot_v2.md §5.4): squeezes and iso-raises.
  if (const size_t plus = t.find('+'); plus != std::string::npos) {
    std::string per = t.substr(plus + 1);
    t.erase(plus);
    while (!t.empty() && t.back() == ' ') t.pop_back();
    while (!per.empty() && per.front() == ' ') per.erase(per.begin());
    if (!per.ends_with("bb/caller") || per.size() <= 9)
      return "write a per-caller term as +1bb/caller (big blinds per caller)";
    const std::string m = per.substr(0, per.size() - 9);
    char* end = nullptr;
    const double v = std::strtod(m.c_str(), &end);
    if (!end || *end || !std::isfinite(v) || std::isspace(static_cast<unsigned char>(m.front())) || v <= 0)
      return "the per-caller term must be a positive number of bb: " + m;
    if (t.empty()) return "a size is needed before the per-caller term, e.g. 3x+1bb/caller";
  }
  std::string unit;
  if (t.size() > 2 && t.ends_with("bb"))
    unit = "bb";
  else if (t.size() > 1 && t.ends_with("x"))
    unit = "x";
  else
    return "write the size in bb (2.5bb) or as a multiple of the last bet (3x)";
  const std::string num = t.substr(0, t.size() - unit.size());
  char* end = nullptr;
  const double v = std::strtod(num.c_str(), &end);
  if (num.empty() || !end || *end || !std::isfinite(v) || std::isspace(static_cast<unsigned char>(num.front())))
    return "not a number: " + num;
  if (v <= 0) return "the size must be positive";
  if (unit == "x" && v <= 1) return "a raise multiple must be above 1x";
  return {};
}

std::vector<std::string> split_sizes(std::string_view text) {
  // Every comma separates two sizes (an empty one is kept, for check_sizes to name); a blank text is no size.
  std::vector<std::string> out;
  if (std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c); })) return out;
  size_t i = 0;
  while (true) {
    const size_t j = std::min(text.find(',', i), text.size());
    std::string part(text.substr(i, j - i));
    // Blanks never mean anything in a size ("3x + 1bb/caller" is "3x+1bb/caller").
    part.erase(std::remove_if(part.begin(), part.end(), [](unsigned char c) { return std::isspace(c); }), part.end());
    out.push_back(std::move(part));
    if (j == text.size()) break;
    i = j + 1;
  }
  return out;
}

std::string sizes_text(std::string_view text) {
  std::string t;
  for (const std::string& z : split_sizes(text)) t += (t.empty() ? "" : ", ") + z;
  return t;
}

std::string check_sizes(std::string_view text, bool optional) {
  const std::vector<std::string> v = split_sizes(text);
  if (v.empty()) return optional ? std::string() : "a size is needed, e.g. 2.5bb or 3x (several: 4x, 5.5x)";
  if (v.size() > size_t(kMaxPreflopSizes))
    return "at most " + std::to_string(kMaxPreflopSizes) + " sizes (" + std::to_string(v.size()) + " given)";
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i].empty()) return "an empty size in the list (two commas, or one at the end)";
    if (std::string e = check_size(v[i]); !e.empty()) return v.size() > 1 ? v[i] + ": " + e : e;
  }
  return {};
}

std::vector<std::string> open_positions(int seats) {
  std::vector<std::string> names = position_names(seats);
  if (seats < 3) return {};
  return {names.begin() + 2, names.end()};
}

namespace {
const PreflopPreset* find_in(const std::vector<PreflopPreset>& v, std::string_view key) {
  for (const auto& p : v)
    if (p.key == key) return &p;
  return nullptr;
}
}  // namespace

const std::vector<PreflopPreset>& preflop_presets() {
  static const std::vector<PreflopPreset> kPresets = [] {
    std::vector<PreflopPreset> v;
    auto standard = [&](std::string key, int seats, std::string tip, std::string sb_open = "3bb") {
      PreflopSetup s;
      s.seats = seats;
      s.sizes.sb_open = std::move(sb_open);
      v.push_back({std::move(key), s.title(), std::move(tip), s});
    };
    standard("6max_100bb", 6,
             "The default game: 6 seats, 100bb, blinds 0.5/1, no ante, open 2.5bb (SB 3bb); 3-bets 3x in position, "
             "SB 4x, BB 5x, squeeze 4.5x + 2.5bb a caller; 4-bets 2.2x in position, 2.5x out of position, cold 2.4x; "
             "SB completes when folded to, rake-free; pots that reach the flop are heads-up");
    // Heads-up the SB is the button: it opens 2.5bb like the other seats' opens (user decision 2026-12-08).
    standard("hu_100bb", 2, "Heads-up, 100bb, blinds 0.5/1, the button (SB) opens 2.5bb, the other sizes as 6-max",
             "2.5bb");
    standard("3max_100bb", 3, "Three-handed, 100bb, the same sizes as 6-max");
    // MC7b: the same games with an abstracted heads-up postflop (an MC10 blueprint; the MC9 default abstraction).
    auto with_postflop = [&](std::string key, std::string base, std::string tip) {
      PreflopSetup s = find_in(v, base)->setup;
      s.postflop = true;
      v.push_back({std::move(key), s.title(), std::move(tip), s});
    };
    with_postflop("6max_100bb_blueprint", "6max_100bb",
                  "The default game with postflop play: heads-up pots play the flop, turn and river over card "
                  "buckets (2 sizes a street, raises 3x) instead of being paid at equity; needs the default card "
                  "abstraction");
    with_postflop("hu_100bb_blueprint", "hu_100bb", "Heads-up 100bb with postflop play over card buckets");
    auto pushfold = [&](int seats, double bb) {
      PreflopSetup s;
      s.profile = PreflopProfile::kPushFold;
      s.capped_rules = false;  // no sized raises: push / fold writes no tree.capped_raises (MC20b)
      s.seats = seats;
      s.stack_bb = bb;
      v.push_back({"pf_" + std::to_string(seats) + "_" + trim_number(bb) + "bb", s.title(),
                   "Push/fold with equal stacks: every seat folds or goes all-in", s});
    };
    for (const double bb : {10.0, 15.0, 20.0}) pushfold(2, bb);
    for (const double bb : {10.0, 15.0}) pushfold(3, bb);
    for (const double bb : {10.0, 15.0}) pushfold(6, bb);
    return v;
  }();
  return kPresets;
}

const std::vector<PreflopPreset>& plo_preflop_presets() {
  static const std::vector<PreflopPreset> kPresets = [] {
    std::vector<PreflopPreset> v;
    auto make = [&](std::string key, int seats, double stack_bb, bool postflop, std::string tip) {
      PreflopSetup s;
      s.variant = "plo4";
      s.limit = "pl";
      s.seats = seats;
      s.stack_bb = stack_bb;
      s.postflop = postflop;
      s.sizes.open = "3bb";
      s.sizes.sb_open = "3bb";
      s.sizes.bb_vs_limp = "3x";
      s.sizes.threebet_ip = "3x";
      s.sizes.threebet_sb = "3x";
      s.sizes.threebet_bb = "3x";
      s.sizes.squeeze = "";
      s.sizes.fourbet_ip = "3x";
      s.sizes.fourbet_oop = "3x";
      s.sizes.cold_fourbet = "";
      v.push_back({std::move(key), s.title(), std::move(tip), s});
    };
    make("plo4_hu_100bb", 2, 100, false,
         "Heads-up PLO4, 100bb, pot-limit rules (open 3bb, 3-bet 3x, 4-bet 3x, pot-limit maximum), rake-free");
    make("plo4_hu_100bb_blueprint", 2, 100, true,
         "Heads-up PLO4, 100bb, pot-limit with abstracted postflop (33%/pot flop, 50%/pot turn & river, raise pot)");
    make("plo4_3max_100bb", 3, 100, false, "Three-handed PLO4, 100bb, pot-limit rules, rake-free");
    make("plo4_6max_100bb", 6, 100, false, "6-max PLO4, 100bb, pot-limit rules, rake-free");
    make("plo4_hu_20bb", 2, 20, false, "Short-stack heads-up PLO4, 20bb, pot-limit rules, rake-free");
    return v;
  }();
  return kPresets;
}

const PreflopPreset* find_preflop_preset(std::string_view key) {
  for (const auto& p : preflop_presets())
    if (p.key == key) return &p;
  for (const auto& p : plo_preflop_presets())
    if (p.key == key) return &p;
  return nullptr;
}

// ---- UA3: the Postflop section ------------------------------------------------------------------------------

namespace {

constexpr const char* kStreetNames[3] = {"flop", "turn", "river"};

// Why a sizes tree is more than the section shows and writes back ("" when it is not): keys that change what the
// sizes mean (donk bets, one size after a raise, tree edits that name size paths, limit betting) or that the section
// does not know. Keys kept as they are and that only adjust the sizes (all-in thresholds, merging, min bet, ...) pass.
std::string tree_beyond_menu(const json& t) {
  static const char* const kKept[] = {
      "kind",         "syntax",        "sizes",           "raise_cap", "cap_mode", "allin_threshold_pct_stack",
      "add_allin",    "add_allin_spr", "force_allin_spr", "merging",   "dont_3bet", "force_flop",
      "min_bet",      "one_size_after_raise", "edits"};  // the last two are checked below
  for (const auto& [k, v] : t.items())
    if (std::find_if(std::begin(kKept), std::end(kKept), [&](const char* x) { return k == x; }) == std::end(kKept))
      return "Tree option \"" + k + "\": shown, kept as the file has it.";
  if (const json* ed = member_of(t, "edits"); ed && !(ed->is_array() && ed->empty()))
    return "Tree edits name these sizes: shown, kept as the file has them.";
  if (member_of(t, "one_size_after_raise")) return "One size after a raise: shown, kept as the file has it.";
  if (const json* cm = member_of(t, "cap_mode"); cm && !(cm->is_string() && (*cm == "nl" || *cm == "max")))
    return "Limit betting: shown, kept as the file has it.";
  if (const json* rc = member_of(t, "raise_cap")) {
    bool ok = rc->is_array() && rc->size() == 3;
    if (ok)
      for (const json& x : *rc) ok = ok && (x.is_null() || (x.is_number_integer() && x.get<int64_t>() >= 0));
    if (!ok) return "A raise cap the section does not read: shown, kept.";
  }
  if (const json* sz = member_of(t, "sizes"); sz && sz->is_object()) {
    for (const auto& [k, v] : sz->items())
      if (k != "flop" && k != "turn" && k != "river" && k != "donk")
        return "Sizes \"" + k + "\": shown, kept as the file has them.";
    if (const json* dk = member_of(*sz, "donk")) {
      if (!dk->is_object()) return "Donk bets set: shown, kept as the file has them.";
      for (const auto& [k, v] : dk->items())
        if (!v.is_null() && !(v.is_string() && v.get_ref<const std::string&>().find_first_not_of(" \t") ==
                                                   std::string::npos))
          return "Donk bets set: shown, kept as the file has them.";
    }
  }
  return {};
}

// A street's entries read as the section shows them: the first entry's bet and raise; `why` says why the section
// cannot write them back ("" when every entry is {role, bet, raise} with text sizes and both roles agree).
struct StreetRead {
  std::string bet, raise, why;
};
StreetRead street_sizes(const json* entries) {
  StreetRead r;
  if (!entries || !entries->is_array() || entries->empty()) {
    r.why = "A street without sizes: shown, kept as the file has it.";
    return r;
  }
  bool first = true;
  for (const json& e : *entries) {
    if (!e.is_object()) {
      r.why = "Sizes the section does not read: shown, kept.";
      continue;
    }
    std::string bet, raise;
    for (const auto& [k, v] : e.items()) {
      if (k != "role" && k != "bet" && k != "raise") {
        if (r.why.empty()) r.why = "Per-player options (" + k + "): shown, kept as the file has them.";
      } else if (k != "role" && !v.is_null() && !v.is_string()) {
        if (r.why.empty()) r.why = "Sizes that are not text: shown, kept as the file has them.";
      }
    }
    if (const json* b = member_of(e, "bet"); b && b->is_string()) bet = b->get<std::string>();
    if (const json* x = member_of(e, "raise"); x && x->is_string()) raise = x->get<std::string>();
    if (first) {
      r.bet = bet;
      r.raise = raise;
      first = false;
    } else if ((bet != r.bet || raise != r.raise) && r.why.empty()) {
      r.why = "Sizes differ by role: the first role's shown, all kept.";
    }
  }
  return r;
}

std::array<int, 3> read_raise_cap(const json& tree) {
  std::array<int, 3> cap{-1, -1, -1};
  const json* rc = member_of(tree, "raise_cap");
  if (!rc) return cap;
  auto one = [](const json& x) {
    return x.is_number_integer() && x.get<int64_t>() >= 0 && x.get<int64_t>() <= 1000 ? int(x.get<int64_t>()) : -1;
  };
  if (rc->is_number_integer()) {
    cap.fill(one(*rc));
  } else if (rc->is_array()) {
    for (size_t i = 0; i < 3 && i < rc->size(); ++i) cap[i] = one((*rc)[i]);
  }
  return cap;
}

}  // namespace

std::optional<PostflopMenu> postflop_menu(std::string_view text) {
  const json s = spot_object(text);
  if (!spot_is_preflop(s)) return std::nullopt;
  const json* tree = member_of(s, "tree");
  const json* pf = tree ? member_of(*tree, "postflop") : nullptr;
  if (!pf || !pf->is_array() || pf->empty()) return std::nullopt;
  PostflopMenu m;
  m.editable = true;
  auto not_editable = [&](const std::string& why) {
    if (m.editable) m.note = why;
    m.editable = false;
  };
  bool first = true;
  for (const auto& r : *pf) {
    const json* t = member_of(r, "tree");
    const json* kind = t ? member_of(*t, "kind") : nullptr;
    if (!t || !t->is_object() || (kind && !(kind->is_string() && *kind == "sizes"))) {
      not_editable("Rules that are not size menus: kept as the file has them.");
      continue;
    }
    PostflopMenu rm;
    if (const json* sy = member_of(*t, "syntax")) {
      if (sy->is_string() && (*sy == "pio" || *sy == "engine"))
        rm.pio_syntax = *sy == "pio";
      else
        not_editable("A size syntax the section does not read: shown, kept.");
    }
    rm.raise_cap = read_raise_cap(*t);
    if (const std::string why = tree_beyond_menu(*t); !why.empty()) not_editable(why);
    const json* sizes = member_of(*t, "sizes");
    for (int st = 0; st < 3; ++st) {
      const StreetRead z = street_sizes(sizes ? member_of(*sizes, kStreetNames[st]) : nullptr);
      rm.bet[size_t(st)] = z.bet;
      rm.raise[size_t(st)] = z.raise;
      if (!z.why.empty()) not_editable(z.why);
    }
    if (first) {
      m.bet = rm.bet;
      m.raise = rm.raise;
      m.raise_cap = rm.raise_cap;
      m.pio_syntax = rm.pio_syntax;
      first = false;
    } else if (rm.bet != m.bet || rm.raise != m.raise || rm.raise_cap != m.raise_cap ||
               rm.pio_syntax != m.pio_syntax) {
      not_editable("Pot types with different menus: the first shown, all kept.");
    }
  }
  if (first) return std::nullopt;  // no rule the section can read
  return m;
}

std::optional<std::string> patch_postflop_menu(std::string_view text, const PostflopMenu& to) {
  using ojson = nlohmann::ordered_json;
  const std::optional<PostflopMenu> from = postflop_menu(text);
  if (!from || !from->editable) return std::nullopt;
  for (int st = 0; st < 3; ++st) {
    if (!gs::api::parse_sizes(to.bet[size_t(st)], false, from->pio_syntax).status.ok()) return std::nullopt;
    if (!gs::api::parse_sizes(to.raise[size_t(st)], true, from->pio_syntax).status.ok()) return std::nullopt;
  }
  if (to.raise_cap != from->raise_cap)
    for (const int v : to.raise_cap)
      if (v < -1 || v > kMaxBettingCap - 1) return std::nullopt;
  ojson doc = ojson::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return std::nullopt;
  ojson* spot = &doc;
  if (const auto sp = doc.find("spot"); sp != doc.end() && sp->is_object()) spot = &*sp;
  // postflop_menu found every rule a sizes tree with all three streets' entries objects: the keys below exist
  // (at() would throw otherwise: no partial edit is returned).
  try {
    for (auto& r : spot->at("tree").at("postflop")) {
      ojson& t = r.at("tree");
      for (int st = 0; st < 3; ++st)
        for (auto& e : t.at("sizes").at(kStreetNames[st])) {
          // Only what changed is written: an untouched street keeps its text exactly.
          if (to.bet[size_t(st)] != from->bet[size_t(st)]) e["bet"] = to.bet[size_t(st)];
          if (to.raise[size_t(st)] != from->raise[size_t(st)]) e["raise"] = to.raise[size_t(st)];
        }
      if (to.raise_cap != from->raise_cap) {
        if (to.raise_cap == std::array<int, 3>{-1, -1, -1}) {
          t.erase("raise_cap");
        } else {
          ojson cap = ojson::array();
          for (int v : to.raise_cap) cap.push_back(v < 0 ? ojson(nullptr) : ojson(v));
          t["raise_cap"] = cap;
        }
      }
    }
  } catch (const std::exception&) {
    return std::nullopt;
  }
  return doc.dump();
}

std::string betting_cap_text(const std::array<int, 3>& raise_cap) {
  auto one = [](int v) { return v < 0 ? std::string("-") : std::to_string(v + 1); };
  if (raise_cap[0] == raise_cap[1] && raise_cap[1] == raise_cap[2])
    return raise_cap[0] < 0 ? std::string() : one(raise_cap[0]);
  return one(raise_cap[0]) + " / " + one(raise_cap[1]) + " / " + one(raise_cap[2]);
}

std::optional<std::array<int, 3>> parse_betting_cap(std::string_view text, std::string* error) {
  std::vector<std::string> parts(1);
  for (const char c : text) {
    if (c == '/' || c == ',')
      parts.emplace_back();
    else if (!std::isspace(static_cast<unsigned char>(c)))
      parts.back() += c;
  }
  auto fail = [&](const std::string& m) -> std::optional<std::array<int, 3>> {
    if (error) *error = m;
    return std::nullopt;
  };
  if (parts.size() != 1 && parts.size() != 3) return fail("one number for every street, or flop / turn / river");
  const std::string range = "bets a street: a whole number from 1 to " + std::to_string(kMaxBettingCap) +
                            " (the opening bet counts), or - for no cap";
  std::array<int, 3> cap{};
  for (size_t i = 0; i < parts.size(); ++i) {
    const std::string& p = parts[i];
    int v = -1;
    if (!(p.empty() || p == "-")) {
      if (p.size() > 3 || !std::all_of(p.begin(), p.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return fail(range);
      const int bets = std::atoi(p.c_str());
      if (bets < 1 || bets > kMaxBettingCap) return fail(range);
      v = bets - 1;  // tree.raise_cap counts the raises after the opening bet
    }
    if (parts.size() == 1)
      cap.fill(v);
    else
      cap[i] = v;
  }
  return cap;
}

BlueprintAbstraction blueprint_abstraction(std::string_view options_json) {
  BlueprintAbstraction b;
  const json o = json::parse(options_json.empty() ? std::string_view("{}") : options_json, nullptr, false);
  if (!o.is_object()) return b;
  if (const json* a = member_of(o, "abstraction"))
    if (const json* fp = member_of(*a, "fingerprint"); fp && fp->is_string()) b.fingerprint = fp->get<std::string>();
  {  // all zeros: none chosen (the engine's reading, preflop_backend.cpp)
    const std::string_view hex =
        std::string_view(b.fingerprint).starts_with("sha256:") ? std::string_view(b.fingerprint).substr(7)
                                                               : std::string_view(b.fingerprint);
    if (!hex.empty() && hex.find_first_not_of('0') == std::string_view::npos) b.fingerprint.clear();
  }
  if (const json* k = member_of(o, "buckets"))
    for (int st = 0; st < 3; ++st)
      if (const json* v = member_of(*k, kStreetNames[st]);
          v && v->is_number_integer() && v->get<int64_t>() > 0 && v->get<int64_t>() <= int64_t(UINT32_MAX))
        b.buckets[size_t(st)] = uint32_t(v->get<int64_t>());
  const auto presets = gs::api::abstraction_presets();
  for (size_t i = 0; i < presets.size(); ++i)
    if (!b.fingerprint.empty() && presets[i].fingerprint == b.fingerprint) b.preset = int(i);
  return b;
}

std::string with_abstraction_preset(std::string_view options_json, size_t index) {
  const auto presets = gs::api::abstraction_presets();
  if (index >= presets.size() || presets[index].fingerprint.size() < 8) return std::string(options_json);
  json o = json::parse(options_json.empty() ? std::string_view("{}") : options_json, nullptr, false);
  if (!o.is_object()) o = json::object();
  const auto& p = presets[index];
  o["abstraction"] = {{"fingerprint", p.fingerprint}, {"file_hint", p.fingerprint.substr(7) + ".gsabs"}};
  o["buckets"] = {{"flop", p.buckets}, {"turn", p.buckets}, {"river", p.buckets}};
  return o.dump();
}

std::string abstraction_preset_title(const gs::api::AbstractionPreset& p) {
  const std::string k = NumberFormat::thousands(int64_t(p.buckets)) + " buckets a street";
  if (p.id == "bringup") return "Bring-up: " + k;
  if (p.id == "default") return "Default: " + k;
  return "Ladder: " + k;
}

// ---- Engine metrics -----------------------------------------------------------------------------------------

MetricDisplay primary_metric_display(std::string_view engine_id) {
  for (const auto& e : listed_engines()) {
    if (e.id != engine_id) continue;
    for (const auto& m : e.metrics)
      if (m.id == e.primary_metric)
        return {m.id, m.label, m.unit, m.lower_is_better, m.id == "exploitability_pct"};
  }
  if (engine_id.starts_with("hu_postflop"))
    return {"exploitability_pct", "Exploitability", "% pot", true, true};
  if (engine_id == "pushfold_exact") return {"nashconv_mbb", "NashConv", "mbb/hand", true, false};
  return {"avg_pos_regret_mbb", "Average positive regret", "mbb/hand", true, false};
}

MetricDisplay metric_display(std::string_view engine_id, std::string_view metric_id) {
  for (const auto& e : listed_engines()) {
    if (e.id != engine_id) continue;
    for (const auto& m : e.metrics)
      if (m.id == metric_id) return {m.id, m.label, m.unit, m.lower_is_better, m.id == "exploitability_pct"};
  }
  return {std::string(metric_id), std::string(metric_id), "", true, false};
}

std::string format_metric(const MetricDisplay& m, double v) {
  if (m.unit == "% pot") return NumberFormat::fixed(v, 2) + "% pot";
  if (m.unit == "%") return NumberFormat::fixed(v, 1) + "%";
  // Three significant digits: two decimals below 10, one below 100, none from there. Chosen on the rounded text,
  // so they drop exactly where it gains an integer digit (9.996 is "10.0", not "10.00"; 99.96 is "100").
  std::string s;
  for (int d = 2;; --d) {
    s = NumberFormat::fixed(v, d);
    const size_t start = !s.empty() && s[0] == '-' ? 1 : 0, dot = s.find('.');
    if (d == 0 || int((dot == std::string::npos ? s.size() : dot) - start) + d <= 3) break;
  }
  return s + (m.unit.empty() ? "" : " " + m.unit);
}

}  // namespace gs::app
