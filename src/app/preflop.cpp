#include "app/preflop.hpp"

#include <algorithm>
#include <cmath>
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

// The standard profile's rule list (spot_v2.md §5.7, schemas/examples/v2/6max_100bb.ispot).
json standard_rules(const PreflopSizes& z, bool open_limps) {
  json rules = json::array();
  rules.push_back(rule({{"facing", "unopened"}, {"position", {"SB"}}}, {"fold", "call", "raise"}, {z.sb_open}));
  rules.push_back(rule({{"facing", "unopened"}},
                       open_limps ? std::vector<std::string>{"fold", "call", "raise"}
                                  : std::vector<std::string>{"fold", "raise"},
                       {z.open}));
  rules.push_back(rule({{"facing", "limp"}, {"position", {"BB"}}}, {"check", "raise"}, {z.bb_vs_limp}));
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

json rake_json(RakePreset r) {
  switch (r) {
    case RakePreset::kLow:
      return {{"pct", 5}, {"cap", 4 * kBb}};
    case RakePreset::kHigh:
      return {{"pct", 5}, {"cap", 60}};
    default:
      return {{"pct", 0}};
  }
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
  if (rake == RakePreset::kNone)
    t += ", rake-free";
  else
    t += ", rake " + std::string(rake_preset_title(rake));
  return t;
}

std::string preflop_spot_json(const PreflopSetup& s) {
  const int n = std::clamp(s.seats, 2, 10);
  const auto names = position_names(n);
  json seats = json::array();
  const int64_t stack = std::max<int64_t>(1, int64_t(std::llround(s.stack_bb * double(kBb))));
  for (int i = 0; i < n; ++i) seats.push_back({{"id", names[size_t(i)]}, {"stack", stack}});
  json game = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", kBb}, {"sb", kBb / 2}, {"ante", {{"mode", "none"}}}};
  if (!s.ante_json.empty()) {
    const json a = json::parse(s.ante_json, nullptr, false);
    if (a.is_object()) game["ante"] = a;
  }
  game["rake"] = rake_json(s.rake);
  if (s.rake == RakePreset::kCustom && !s.custom_rake_json.empty()) {
    const json r = json::parse(s.custom_rake_json, nullptr, false);
    if (r.is_object()) game["rake"] = r;
  }
  json tree = {{"kind", "rules"}, {"max_postflop_players", s.max_postflop_players}};
  if (s.open_limps) tree["open_limps"] = true;
  json rules = s.profile == PreflopProfile::kPushFold ? pushfold_rules() : standard_rules(s.sizes, s.open_limps);
  if (s.profile == PreflopProfile::kCustom) {
    const json r = json::parse(s.custom_rules_json, nullptr, false);
    if (r.is_array()) rules = r;
  }
  tree["preflop"] = std::move(rules);
  json spot = {{"schema", "gs.spot/2"}, {"game", std::move(game)}, {"seats", std::move(seats)},
               {"start", {{"street", "preflop"}}}, {"tree", std::move(tree)}};
  return spot.dump();
}

std::optional<PreflopSetup> preflop_setup_from_spot(std::string_view text) {
  const json s = spot_object(text);
  if (!spot_is_preflop(s)) return std::nullopt;
  PreflopSetup p;
  const auto seats = s.find("seats");
  if (seats == s.end() || !seats->is_array() || seats->size() < 2) return std::nullopt;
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
      else if (simple && pct == 5 && std::abs(capv - 4 * bb) < 1e-9)
        p.rake = RakePreset::kLow;
      else if (simple && pct == 5 && std::abs(capv - 0.6 * bb) < 1e-9)
        p.rake = RakePreset::kHigh;
      else {
        p.rake = RakePreset::kCustom;
        p.custom_rake_json = r->dump();
      }
    }
  }
  double first = -1;
  for (const auto& seat : *seats) {
    const double st = seat.is_object() && seat.contains("stack") && seat["stack"].is_number() ? seat["stack"].get<double>() : 0;
    if (first < 0) first = st;
    if (st != first) p.equal_stacks = false;
  }
  p.stack_bb = first / bb;
  const json tree = s.value("tree", json::object());
  p.max_postflop_players = tree.value("max_postflop_players", 2);
  p.open_limps = tree.value("open_limps", false);
  const json rules = tree.value("preflop", json::array());
  // Which profile: push/fold, the standard list with its sizes read back, else custom (kept verbatim).
  if (rules == pushfold_rules()) {
    p.profile = PreflopProfile::kPushFold;
  } else {
    PreflopSizes z;
    if (rules.is_array() && rules.size() == 7) {
      z.sb_open = first_raise(rules[0]);
      z.open = first_raise(rules[1]);
      z.bb_vs_limp = first_raise(rules[2]);
      z.threebet_oop = first_raise(rules[3]);
      z.threebet_ip = first_raise(rules[4]);
      z.fourbet = first_raise(rules[5]);
    }
    if (rules == standard_rules(z, p.open_limps)) {
      p.profile = PreflopProfile::kStandard;
      p.sizes = z;
    } else {
      p.profile = PreflopProfile::kCustom;
      p.custom_rules_json = rules.dump();
    }
  }
  if (std::abs(bb - double(kBb)) > 1e-9 && p.profile != PreflopProfile::kCustom) {
    // Another chip scale: keep the rules as they are (they may name chip sizes) and say "custom".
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
  e.engine_id = "nlhe_mccfr";
  e.options_json = "{}";  // the engine's defaults (mccfr.md §6: deterministic mode for push/fold trees)
  d.engine = e;
  gs::api::Targets t;
  t.target_metric = 0;  // nlhe_mccfr: stop by time or iterations (mccfr.md §7)
  t.max_iterations = 0;
  t.max_seconds = s.profile == PreflopProfile::kPushFold ? 120 : 600;
  d.targets = t;
  return d;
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

const std::vector<PreflopPreset>& preflop_presets() {
  static const std::vector<PreflopPreset> kPresets = [] {
    std::vector<PreflopPreset> v;
    auto standard = [&](std::string key, int seats, std::string tip) {
      PreflopSetup s;
      s.seats = seats;
      v.push_back({std::move(key), s.title(), std::move(tip), s});
    };
    standard("6max_100bb", 6,
             "The default game: 6 seats, 100bb, blinds 0.5/1, no ante, open 2.5bb (SB 3bb), SB completes when folded "
             "to, rake-free; pots that reach the flop are heads-up");
    standard("hu_100bb", 2, "Heads-up, 100bb, blinds 0.5/1, the same sizes");
    standard("3max_100bb", 3, "Three-handed, 100bb, the same sizes");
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
