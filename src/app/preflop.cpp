#include "app/preflop.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

constexpr int64_t kBb = 100;  // chips per big blind of every preflop preset (spot_v2.md §4: integer chips)

// The spot object of a gs.spot/2 text or of the "spot" of a gs.spotdoc/2; discarded json when neither.
json spot_object(std::string_view text) {
  json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return json(json::value_t::discarded);
  if (const auto sp = j.find("spot"); sp != j.end() && sp->is_object()) return *sp;
  return j;
}

bool spot_is_preflop(const json& s) {
  if (!s.is_object() || s.value("schema", std::string()) != "gs.spot/2") return false;
  const auto st = s.find("start");
  const auto tr = s.find("tree");
  const json* street = nullptr;
  if (st != s.end() && st->is_object())
    if (const auto it = st->find("street"); it != st->end() && it->is_string()) street = &*it;
  if (street) return *street == "preflop";
  return tr != s.end() && tr->is_object() && tr->value("kind", std::string()) == "rules";
}

json rule(json when, std::vector<std::string> allow, std::vector<std::string> raise = {}) {
  json r = json::object();
  if (!when.empty()) r["when"] = std::move(when);
  r["allow"] = std::move(allow);
  if (!raise.empty()) r["raise"] = std::move(raise);
  return r;
}

// The standard profile's rule list (spot_v2.md §5.7, schemas/examples/v2/6max_100bb.ispot). With open limps
// the seats facing a limp get their own rule (iso-raise, kIsoRaise) after the big blind's.
json standard_rules(const PreflopSizes& z, bool open_limps) {
  json rules = json::array();
  rules.push_back(rule({{"facing", "unopened"}, {"position", {"SB"}}}, {"fold", "call", "raise"}, {z.sb_open}));
  rules.push_back(rule({{"facing", "unopened"}},
                       open_limps ? std::vector<std::string>{"fold", "call", "raise"}
                                  : std::vector<std::string>{"fold", "raise"},
                       {z.open}));
  rules.push_back(rule({{"facing", "limp"}, {"position", {"BB"}}}, {"check", "raise"}, {z.bb_vs_limp}));
  if (open_limps)
    rules.push_back(rule({{"facing", "limp"}}, {"fold", "call", "raise", "allin"}, {std::string(kIsoRaise)}));
  rules.push_back(rule({{"level", 1}, {"position", {"SB", "BB"}}}, {"fold", "call", "raise", "allin"}, {z.threebet_oop}));
  rules.push_back(rule({{"level", 1}}, {"fold", "call", "raise", "allin"}, {z.threebet_ip}));
  rules.push_back(rule({{"level", 2}}, {"fold", "call", "raise", "allin"}, {z.fourbet}));
  rules.push_back(rule(json::object(), {"fold", "call", "allin"}));
  return rules;
}

json pushfold_rules() {
  json rules = json::array();
  rules.push_back(rule(json::object(), {"fold", "allin"}));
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
  return s.profile == PreflopProfile::kPushFold ? pushfold_rules() : standard_rules(s.sizes, s.open_limps);
}

// The first size of a rule's raise list, "" when absent.
std::string first_raise(const json& r) {
  const auto it = r.find("raise");
  if (it == r.end() || !it->is_array() || it->empty() || !(*it)[0].is_string()) return {};
  return (*it)[0].get<std::string>();
}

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
  std::string t = seats == 2 ? "Heads-up" : seats == 3 ? "3-handed" : std::to_string(seats) + "-max";
  if (profile == PreflopProfile::kPushFold) t += " push/fold";
  t += " " + (equal_stacks ? trim_number(stack_bb) + "bb" : std::string("mixed stacks"));
  if (profile == PreflopProfile::kCustom) t += ", custom rules";
  if (postflop) t += ", with postflop";
  if (rake == RakePreset::kNone)
    t += ", rake-free";
  else
    t += ", rake " + std::string(rake_preset_title(rake));
  return t;
}

std::string default_postflop_json() {
  static const std::string kMenu = [] {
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
  return kMenu;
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
  json seats = plain_seats_json(n, s.stack_bb, double(kBb));
  json game = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", kBb}, {"sb", kBb / 2}, {"ante", {{"mode", "none"}}}};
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
  json rules = profile_rules(s);
  if (s.profile == PreflopProfile::kCustom) {
    const json r = json::parse(s.custom_rules_json, nullptr, false);
    if (r.is_array()) rules = r;
  }
  tree["preflop"] = std::move(rules);
  if (s.postflop && s.profile != PreflopProfile::kPushFold) {
    json pf = json::parse(s.custom_postflop_json.empty() ? default_postflop_json() : s.custom_postflop_json, nullptr, false);
    tree["postflop"] = pf.is_array() ? pf : json::parse(default_postflop_json());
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
  // Rake: a preset replaces game.rake (in the spot's chips); "as in the file" keeps it.
  if (to.rake != from->rake && to.rake != RakePreset::kCustom) {
    ojson& game = (*spot)["game"];
    if (!game.is_object()) return std::nullopt;
    game["rake"] = ojson::parse(rake_json(to.rake, bb).dump());
  }
  // The rules tree: the profile's list (a custom list stays), open limps as the tree's setting.
  ojson& tree = (*spot)["tree"];
  if (!tree.is_object()) return std::nullopt;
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
      tree["postflop"] = ojson::parse(default_postflop_json());
    else
      tree.erase("postflop");
  }
  const bool rules_change =
      to.profile != from->profile || to.sizes != from->sizes || to.open_limps != from->open_limps;
  if (rules_change && to.profile != PreflopProfile::kCustom)
    tree["preflop"] = ojson::parse(profile_rules(to).dump());
  return doc.dump();
}

std::optional<PreflopSetup> preflop_setup_from_spot(std::string_view text) {
  const json s = spot_object(text);
  if (!spot_is_preflop(s)) return std::nullopt;
  PreflopSetup p;
  const auto seats = s.find("seats");
  if (seats == s.end() || !seats->is_array() || seats->size() < 2 || seats->size() > 10) return std::nullopt;
  p.seats = int(seats->size());
  double bb = double(kBb);
  const json game = s.value("game", json::object());
  if (game.is_object()) {
    if (const auto b = game.find("bb"); b != game.end() && b->is_number() && b->get<double>() > 0) bb = b->get<double>();
    if (const auto a = game.find("ante"); a != game.end() && a->is_object() && a->value("mode", std::string("none")) != "none")
      p.ante_json = a->dump();
    if (const auto r = game.find("rake"); r != game.end() && r->is_object()) {
      const double pct = r->value("pct", 0.0);
      const auto cap = r->find("cap");
      const double capv = cap != r->end() && cap->is_number() ? cap->get<double>() : -1;
      const bool simple = !r->contains("cap_tiers") && r->value("no_flop_no_drop", true);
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
    if (!seat.is_object() || seat.size() != 2 || seat.value("id", std::string()) != names[i])
      p.plain_seats = false;
  }
  if (!p.equal_stacks) p.plain_seats = false;
  p.stack_bb = first / bb;
  const json tree = s.value("tree", json::object());
  p.max_postflop_players = tree.value("max_postflop_players", 2);
  p.open_limps = tree.value("open_limps", false);
  if (const auto pf = tree.find("postflop"); pf != tree.end() && pf->is_array() && !pf->empty()) {
    p.postflop = true;
    if (*pf != json::parse(default_postflop_json())) p.custom_postflop_json = pf->dump();
  }
  const json rules = tree.value("preflop", json::array());
  // Which profile: push/fold, the standard list with its sizes read back, else custom (kept verbatim). Sizes
  // the tab cannot edit (chip sizes "250c", per-caller terms) make the list custom.
  if (rules == pushfold_rules()) {
    p.profile = PreflopProfile::kPushFold;
  } else {
    PreflopSizes z;
    const size_t n = p.open_limps ? 8 : 7;
    if (rules.is_array() && rules.size() == n) {
      const size_t o = p.open_limps ? 1 : 0;  // the iso-raise rule sits after the big blind's
      z.sb_open = first_raise(rules[0]);
      z.open = first_raise(rules[1]);
      z.bb_vs_limp = first_raise(rules[2]);
      z.threebet_oop = first_raise(rules[3 + o]);
      z.threebet_ip = first_raise(rules[4 + o]);
      z.fourbet = first_raise(rules[5 + o]);
    }
    const bool editable = check_size(z.sb_open).empty() && check_size(z.open).empty() &&
                          check_size(z.bb_vs_limp).empty() && check_size(z.threebet_oop).empty() &&
                          check_size(z.threebet_ip).empty() && check_size(z.fourbet).empty();
    if (editable && rules == standard_rules(z, p.open_limps)) {
      p.profile = PreflopProfile::kStandard;
      p.sizes = z;
    } else {
      p.profile = PreflopProfile::kCustom;
      p.custom_rules_json = rules.dump();
    }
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
  if (blueprint) e.options_json = with_blueprint_options(e.options_json, true);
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
  if (engine_id != "pushfold_exact") return true;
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
  if (s.profile == PreflopProfile::kPushFold && s.rake == RakePreset::kNone &&
      engine_runs_preflop("pushfold_exact", s.seats))
    return "pushfold_exact";
  return "nlhe_mccfr";
}

std::string check_size(std::string_view text) {
  std::string t(text);
  while (!t.empty() && t.back() == ' ') t.pop_back();
  while (!t.empty() && t.front() == ' ') t.erase(t.begin());
  if (t.empty()) return "a size is needed, e.g. 2.5bb or 3x";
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
  if (num.empty() || !end || *end || !std::isfinite(v)) return "not a number: " + num;
  if (v <= 0) return "the size must be positive";
  if (unit == "x" && v <= 1) return "a raise multiple must be above 1x";
  return {};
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
             "The default game: 6 seats, 100bb, blinds 0.5/1, no ante, open 2.5bb (SB 3bb), SB completes when folded "
             "to, rake-free; pots that reach the flop are heads-up");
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

const PreflopPreset* find_preflop_preset(std::string_view key) {
  for (const auto& p : preflop_presets())
    if (p.key == key) return &p;
  return nullptr;
}

// ---- UA3: the Postflop section ------------------------------------------------------------------------------

namespace {

constexpr const char* kStreetNames[3] = {"flop", "turn", "river"};

// The sizes of a street's entries when both roles (every entry) agree; nullopt otherwise.
std::optional<std::pair<std::string, std::string>> street_sizes(const json& entries) {
  if (!entries.is_array() || entries.empty()) return std::nullopt;
  std::optional<std::pair<std::string, std::string>> out;
  for (const auto& e : entries) {
    if (!e.is_object()) return std::nullopt;
    // A donk size or anything beyond bet / raise / role is more than the section shows.
    for (const auto& [k, v] : e.items())
      if (k != "role" && k != "bet" && k != "raise") return std::nullopt;
    const std::string bet = e.value("bet", std::string());
    const std::string raise = e.value("raise", std::string());
    if (out && (out->first != bet || out->second != raise)) return std::nullopt;
    out = std::make_pair(bet, raise);
  }
  return out;
}

std::array<int, 3> read_raise_cap(const json& tree) {
  std::array<int, 3> cap{-1, -1, -1};
  const auto rc = tree.find("raise_cap");
  if (rc == tree.end()) return cap;
  if (rc->is_number_integer()) {
    cap.fill(rc->get<int>());
  } else if (rc->is_array()) {
    for (size_t i = 0; i < 3 && i < rc->size(); ++i)
      if ((*rc)[i].is_number_integer()) cap[i] = (*rc)[i].get<int>();
  }
  return cap;
}

}  // namespace

std::optional<PostflopMenu> postflop_menu(std::string_view text) {
  const json s = spot_object(text);
  if (!spot_is_preflop(s)) return std::nullopt;
  const json tree = s.value("tree", json::object());
  if (!tree.is_object()) return std::nullopt;
  const auto pf = tree.find("postflop");
  if (pf == tree.end() || !pf->is_array() || pf->empty()) return std::nullopt;
  PostflopMenu m;
  m.editable = true;
  auto not_editable = [&](const std::string& why) {
    if (m.editable) m.note = why;
    m.editable = false;
  };
  bool first = true;
  for (const auto& r : *pf) {
    const json t = r.is_object() ? r.value("tree", json::object()) : json::object();
    if (!t.is_object() || t.value("kind", std::string("sizes")) != "sizes") {
      not_editable("Its postflop rules are not size menus: they are kept as the file has them.");
      continue;
    }
    const json sizes = t.value("sizes", json::object());
    PostflopMenu rm;
    rm.pio_syntax = t.value("syntax", std::string("pio")) != "engine";
    rm.raise_cap = read_raise_cap(t);
    for (int st = 0; st < 3; ++st) {
      const json entries = sizes.is_object() ? sizes.value(kStreetNames[st], json::array()) : json::array();
      if (const auto z = street_sizes(entries)) {
        rm.bet[size_t(st)] = z->first;
        rm.raise[size_t(st)] = z->second;
      } else {
        not_editable("Its sizes differ by role (or have donk sizes): the first role's are shown, all are kept.");
        if (entries.is_array() && !entries.empty() && entries[0].is_object()) {
          rm.bet[size_t(st)] = entries[0].value("bet", std::string());
          rm.raise[size_t(st)] = entries[0].value("raise", std::string());
        }
      }
    }
    if (first) {
      m.bet = rm.bet;
      m.raise = rm.raise;
      m.raise_cap = rm.raise_cap;
      m.pio_syntax = rm.pio_syntax;
      first = false;
    } else if (rm.bet != m.bet || rm.raise != m.raise || rm.raise_cap != m.raise_cap ||
               rm.pio_syntax != m.pio_syntax) {
      not_editable("Its pots of different types have different menus: the first is shown, all are kept.");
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
    if (to.raise_cap[size_t(st)] < -1 || to.raise_cap[size_t(st)] > 20) return std::nullopt;
  }
  ojson doc = ojson::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return std::nullopt;
  ojson* spot = &doc;
  if (const auto sp = doc.find("spot"); sp != doc.end() && sp->is_object()) spot = &*sp;
  for (auto& r : (*spot)["tree"]["postflop"]) {
    ojson& t = r["tree"];
    for (int st = 0; st < 3; ++st)
      for (auto& e : t["sizes"][kStreetNames[st]]) {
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
  return doc.dump();
}

std::string raise_cap_text(const std::array<int, 3>& cap) {
  auto one = [](int v) { return v < 0 ? std::string("-") : std::to_string(v); };
  if (cap[0] == cap[1] && cap[1] == cap[2]) return cap[0] < 0 ? std::string() : one(cap[0]);
  return one(cap[0]) + " / " + one(cap[1]) + " / " + one(cap[2]);
}

std::optional<std::array<int, 3>> parse_raise_cap(std::string_view text, std::string* error) {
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
  std::array<int, 3> cap{};
  for (size_t i = 0; i < parts.size(); ++i) {
    const std::string& p = parts[i];
    int v = -1;
    if (!(p.empty() || p == "-")) {
      if (p.size() > 2 || !std::all_of(p.begin(), p.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return fail("a whole number of raises a street (0 to 20), or - for no cap");
      v = std::atoi(p.c_str());
      if (v > 20) return fail("at most 20 raises a street");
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
  if (const auto a = o.find("abstraction"); a != o.end() && a->is_object())
    b.fingerprint = a->value("fingerprint", std::string());
  if (const auto k = o.find("buckets"); k != o.end() && k->is_object())
    for (int st = 0; st < 3; ++st) b.buckets[size_t(st)] = k->value(kStreetNames[st], 0u);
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

std::string format_metric(const MetricDisplay& m, double v) {
  if (m.unit == "% pot") return NumberFormat::fixed(v, 2) + "% pot";
  if (m.unit == "%") return NumberFormat::fixed(v, 1) + "%";
  const int decimals = std::abs(v) >= 100 ? 0 : std::abs(v) >= 10 ? 1 : 2;
  return NumberFormat::fixed(v, decimals) + (m.unit.empty() ? "" : " " + m.unit);
}

}  // namespace gs::app
