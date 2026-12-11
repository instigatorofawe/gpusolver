// PioSOLVER tree configuration text: import and export (decision 3; docs/design/spot_adapter.md §6).
//
// The format (from public examples of saved / copied Pio configurations) is one "#Key#Value" per line,
// starting with "#TreeBuilding#V2". Files saved from a preflop+postflop setup wrap several such blocks in
// "#PreflopConfiguration" ... "#FlopConfigs" / "#Node#<id>" ... "#EndFlop"; the first block is imported and
// everything else is reported. Nothing is dropped silently: every line that is not mapped gets a diagnostic.
#include <cmath>
#include <map>
#include <sstream>

#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

namespace {

constexpr const char* kStreetNames[] = {"flop", "turn", "river"};
constexpr const char* kPioStreet[] = {"Flop", "Turn", "River"};

std::string fmt(double v) { return canonical_number(v); }

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::optional<double> to_num(const std::string& s) {
  const std::string t = trim(s);
  if (t.empty()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (end != t.c_str() + t.size() || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::optional<bool> to_bool(const std::string& s) {
  std::string t = trim(s);
  for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  if (t == "true") return true;
  if (t == "false") return false;
  return std::nullopt;
}

const json* member(const json& o, const char* k) {
  if (!o.is_object()) return nullptr;
  auto it = o.find(k);
  return it == o.end() || it->is_null() ? nullptr : &*it;
}

// OOP / IP seat ids of a gs.spot/2: seats[0] acts first postflop (spot_v2.md §3).
std::array<std::string, 2> seat_ids(const json& spot) {
  std::array<std::string, 2> ids{"OOP", "IP"};
  const json* seats = member(spot, "seats");
  if (!seats || !seats->is_array() || seats->size() != 2) return ids;
  for (int i = 0; i < 2; ++i)
    if (const json* x = member((*seats)[size_t(i)], "id"); x && x->is_string()) ids[i] = *x;
  return ids;
}

json default_base() {
  return json::parse(R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":1},
    "seats":[{"id":"OOP","stack":100,"range":""},{"id":"IP","stack":100,"range":""}],
    "start":{"street":"flop","board":"","pot":10},
    "tree":{"kind":"sizes","sizes":{}}})");
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Import
// ---------------------------------------------------------------------------------------------------------
PioImport import_pio_config(const std::string& text, const std::string& base_spot_json, bool tree_only) {
  PioImport r;
  auto diag = [&](int sev, int line, const std::string& ptr, const std::string& msg) {
    r.diagnostics.push_back({sev, ptr, msg, line});
  };
  json spot;
  bool blank = trim(base_spot_json).empty();
  try {
    spot = blank ? default_base() : json::parse(base_spot_json);
  } catch (const json::exception& e) {
    r.status = {api::Code::kInvalidArgument, std::string("base spot: not JSON: ") + e.what(), ""};
    return r;
  }
  if (const json* sch = member(spot, "schema"); sch && *sch == "gs.spotdoc/2" && member(spot, "spot"))
    spot = spot["spot"];
  const json* sch = member(spot, "schema");
  if (sch && (*sch == "gs.spot/1" || *sch == "gs.spotdoc/1")) {
    r.status = {api::Code::kFormat, std::string("base spot: ") + kLegacySpotMessage, "/schema"};
    return r;
  }
  if (!spot.is_object() || !sch || *sch != "gs.spot/2") {
    r.status = {api::Code::kInvalidArgument, "base spot: not a gs.spot/2 document", "/schema"};
    return r;
  }
  // The members the import writes into must have their schema shape (or be absent / null); anything else is
  // the caller's error, reported at its pointer, not a library exception.
  for (const char* k : {"game", "start", "tree"}) {
    if (const json* x = member(spot, k); x && !x->is_object()) {
      r.status = {api::Code::kInvalidArgument, std::string("base spot: ") + k + " must be an object",
                  std::string("/") + k};
      return r;
    }
  }
  if (const json* pl = member(spot, "seats")) {
    if (!pl->is_array()) {
      r.status = {api::Code::kInvalidArgument, "base spot: seats must be an array", "/seats"};
      return r;
    }
    for (size_t i = 0; i < pl->size(); ++i)
      if (!(*pl)[i].is_object()) {
        r.status = {api::Code::kInvalidArgument, "base spot: seats[" + std::to_string(i) + "] must be an object",
                    "/seats/" + std::to_string(i)};
        return r;
      }
  }
  // The seat (by OOP / IP) the spot fields of the text go to: seats[0] and seats[1], created when absent.
  auto seat_at = [&](int p) -> json& {
    json& arr = spot["seats"];
    if (!arr.is_array()) arr = json::array();
    while (arr.size() < 2) arr.push_back({{"id", arr.empty() ? "OOP" : "IP"}});
    return arr[size_t(p)];
  };
  const auto ids = seat_ids(spot);

  // ---- split into lines and pick the first configuration block ----
  std::vector<std::string> lines;
  {
    std::string cur;
    for (char ch : text) {
      if (ch == '\n') {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        lines.push_back(cur);
        cur.clear();
      } else {
        cur += ch;
      }
    }
    if (!cur.empty()) lines.push_back(cur);
  }
  struct Val {
    std::string value;
    int line;
  };
  std::map<std::string, Val> kv;
  enum class Sec { kTop, kPreflop, kBlock, kIgnoredBlock, kAfterBlock };
  Sec sec = Sec::kTop;
  bool imported = false;
  int ignored_from = 0;
  std::string ignored_node, node;
  auto close_ignored = [&](int last) {
    if (sec == Sec::kIgnoredBlock)
      diag(1, ignored_from, "",
           "configuration" + (ignored_node.empty() ? std::string() : " for node " + ignored_node) +
               " on lines " + std::to_string(ignored_from) + "-" + std::to_string(last) +
               " ignored: only the first configuration in the text is imported");
  };
  for (size_t i = 0; i < lines.size(); ++i) {
    const int ln = int(i) + 1;
    const std::string l = trim(lines[i]);
    if (l.empty()) continue;
    if (l[0] != '#') {
      if (sec != Sec::kIgnoredBlock) diag(1, ln, "", "not a #Key#Value line: ignored");
      continue;
    }
    const size_t h2 = l.find('#', 1);
    const std::string key = h2 == std::string::npos ? l.substr(1) : l.substr(1, h2 - 1);
    const std::string value = h2 == std::string::npos ? std::string() : l.substr(h2 + 1);
    if (h2 == std::string::npos) {  // section markers
      if (key == "PreflopConfiguration") {
        sec = Sec::kPreflop;
        diag(1, ln, "",
             "preflop configuration: not supported by the HU postflop engine; lines up to #FlopConfigs are "
             "ignored");
      } else if (key == "Nodes" || key == "FlopConfigs") {
        if (key == "FlopConfigs") sec = imported ? Sec::kAfterBlock : Sec::kTop;
      } else if (key == "EndFlop") {
        if (sec == Sec::kBlock)
          sec = Sec::kAfterBlock;
        else if (sec == Sec::kIgnoredBlock) {
          close_ignored(ln);
          sec = Sec::kAfterBlock;
        }
      } else if (sec != Sec::kIgnoredBlock) {
        diag(1, ln, "", "unknown section \"" + l + "\": ignored");
      }
      continue;
    }
    if (sec == Sec::kPreflop) {
      diag(0, ln, "", "preflop line ignored: #" + key);
      continue;
    }
    if (key == "Node") {
      if (sec == Sec::kIgnoredBlock) close_ignored(ln - 1);
      node = trim(value);
      if (imported) {
        sec = Sec::kIgnoredBlock;
        ignored_from = ln;
        ignored_node = node;
      } else {
        diag(0, ln, "", "importing the configuration of preflop node " + node);
      }
      continue;
    }
    if (key == "TreeBuilding") {
      if (imported && sec != Sec::kIgnoredBlock) {
        sec = Sec::kIgnoredBlock;
        ignored_from = ln;
        ignored_node.clear();
      } else if (!imported) {
        imported = true;
        sec = Sec::kBlock;
        if (trim(value) != "V2") diag(1, ln, "", "tree building format \"" + value + "\": read as V2");
      }
      continue;
    }
    if (sec == Sec::kIgnoredBlock) continue;
    if (sec != Sec::kBlock) {
      if (!imported) {  // a block without its #TreeBuilding header
        imported = true;
        sec = Sec::kBlock;
      } else {
        diag(1, ln, "", "line after the imported configuration ignored: #" + key);
        continue;
      }
    }
    if (kv.count(key)) diag(1, ln, "", "#" + key + " repeated: the last value is used");
    kv[key] = {value, ln};
  }
  close_ignored(int(lines.size()));
  if (!imported) {
    r.status = {api::Code::kParseError,
                "no PioSOLVER tree configuration found (expected #TreeBuilding#V2 lines)", ""};
    return r;
  }

  // ---- map ----
  std::map<std::string, bool> used;
  auto get = [&](const std::string& k) -> const Val* {
    auto it = kv.find(k);
    if (it == kv.end()) return nullptr;
    used[k] = true;
    return &it->second;
  };
  auto want_bool = [&](const std::string& k) -> std::optional<bool> {
    const Val* v = get(k);
    if (!v) return std::nullopt;
    auto b = to_bool(v->value);
    if (!b) diag(1, v->line, "", "#" + k + ": expected True or False, got \"" + v->value + "\"; ignored");
    return b;
  };
  auto want_num = [&](const std::string& k) -> std::optional<double> {
    const Val* v = get(k);
    if (!v || trim(v->value).empty()) return std::nullopt;
    auto n = to_num(v->value);
    if (!n) diag(2, v->line, "", "#" + k + ": expected a number, got \"" + v->value + "\"");
    return n;
  };

  json& start = spot["start"];
  if (!start.is_object()) start = json::object();
  // Spot fields (kept from the base with tree_only).
  const char* spot_keys[] = {"Range0", "Range1", "Board", "Pot", "EffectiveStacks"};
  if (tree_only) {
    for (const char* k : spot_keys)
      if (const Val* v = get(k); v && !trim(v->value).empty())
        diag(0, v->line, "", std::string("#") + k + " not applied: only the betting structure is loaded");
  } else {
    if (const Val* v = get("Board"); v && !trim(v->value).empty()) {
      std::string b;
      for (char ch : v->value)
        if (!std::isspace(static_cast<unsigned char>(ch))) b += ch;
      if (b.size() == 6 || b.size() == 8 || b.size() == 10) {
        start["board"] = b;
        start["street"] = kStreetNames[b.size() / 2 - 3];
      } else {
        diag(2, v->line, "/start/board", "#Board: expected 3, 4 or 5 cards, got \"" + v->value + "\"");
      }
    }
    for (int p = 0; p < 2; ++p) {
      const std::string k = "Range" + std::to_string(p);
      const Val* v = get(k);
      if (!v || trim(v->value).empty()) continue;
      const std::string ptr = "/seats/" + std::to_string(p) + "/range";
      const std::string t = trim(v->value);
      if (t.find_first_not_of("0123456789. ") == std::string::npos) {
        diag(1, v->line, ptr,
             "#" + k + ": 1326-weight vectors are not supported; range not changed");
        continue;
      }
      try {
        Range::parse(t);
        seat_at(p)["range"] = t;
      } catch (const RangeParseError& e) {
        diag(2, v->line, ptr, "#" + k + ": " + e.what());
      }
    }
    if (const Val* v = get("Pot"); v && !trim(v->value).empty()) {
      std::istringstream is(v->value);
      std::vector<double> nums;
      std::string tok;
      bool ok = true;
      while (is >> tok) {
        auto n = to_num(tok);
        if (!n)
          ok = false;
        else
          nums.push_back(*n);
      }
      if (ok && nums.size() == 1) {
        start["pot"] = nums[0];
        for (int p = 0; p < 2; ++p) seat_at(p).erase("committed");
      } else if (ok && nums.size() == 3) {  // OOP, IP, starting pot (UPI set_pot order)
        start["pot"] = nums[0] + nums[1] + nums[2];
        for (int p = 0; p < 2; ++p) {
          if (nums[0] > 0 || nums[1] > 0)
            seat_at(p)["committed"] = nums[size_t(p)];
          else
            seat_at(p).erase("committed");
        }
      } else {
        diag(2, v->line, "/start/pot",
             "#Pot: expected one number or three (OOP IP pot), got \"" + v->value + "\"");
      }
    }
    if (auto n = want_num("EffectiveStacks")) {
      for (int p = 0; p < 2; ++p) seat_at(p)["stack"] = *n;
    }
  }

  // Tree.
  json t = {{"kind", "sizes"}, {"syntax", "pio"}, {"edits", json::array()}};
  if (const json* bt = member(spot, "tree"); bt && bt->is_object()) {
    for (const char* k : {"add_allin_spr", "force_allin_spr", "merging"})
      if (const json* x = member(*bt, k); x && x->is_number() && x->get<double>() != 0)
        diag(0, 0, std::string("/tree/") + k,
             std::string(k) + " set to 0: the configuration text has no such engine threshold");
  }
  t["add_allin_spr"] = 0;
  t["force_allin_spr"] = 0;
  t["merging"] = 0;
  const std::string board =
      member(start, "board") && start["board"].is_string() ? start["board"].get<std::string>() : "";
  const int first_street = std::max(0, int(board.size() / 2) - 3);
  std::array<std::array<bool, 2>, 3> add{};
  std::array<bool, 3> d3{};
  json sizes = json::object();
  auto size_field = [&](const std::string& k, bool raise, int street, const std::string& ptr) -> std::string {
    const Val* v = get(k);
    if (!v) return "";
    const std::string s = trim(v->value);
    SizeList l = parse_size_list(s, raise, true);
    if (!l.ok()) diag(2, v->line, ptr, "#" + k + ": " + l.error);
    if (street < first_street && !s.empty())
      diag(0, v->line, "",
           "#" + k + " ignored: the spot starts on the " + std::string(kStreetNames[first_street]));
    return s;
  };
  for (int st = 0; st < 3; ++st) {
    const std::string sp = std::string("/tree/sizes/") + kStreetNames[st];
    const std::string oc = std::string(kPioStreet[st]) + "Config.",
                      ic = std::string(kPioStreet[st]) + "ConfigIP.";
    // Entry 0 is OOP's, entry 1 IP's (written below in that order).
    std::string ob = size_field(oc + "BetSize", false, st, sp + "/0/bet");
    const std::string orr = size_field(oc + "RaiseSize", true, st, sp + "/0/raise");
    const std::string ib = size_field(ic + "BetSize", false, st, sp + "/1/bet"),
                      irr = size_field(ic + "RaiseSize", true, st, sp + "/1/raise");
    add[st][0] = want_bool(oc + "AddAllin").value_or(false);
    add[st][1] = want_bool(ic + "AddAllin").value_or(false);
    d3[st] = want_bool(ic + "Dont3bet").value_or(false);
    if (const Val* v = get(oc + "Dont3bet"); v && to_bool(v->value).value_or(false))
      diag(1, v->line, "", "#" + oc + "Dont3bet ignored: \"don't 3-bet\" applies to the IP player");
    const Val* dv = get(oc + "DonkBetSize");
    const std::string donk = dv ? trim(dv->value) : "";
    if (st == 0) {
      // Saves where OOP called preflop keep OOP's flop lead in FlopConfig.DonkBetSize with
      // FlopConfig.BetSize empty: that lead is OOP's flop bet (spot_adapter.md §6).
      if (!donk.empty() && ob.empty() && first_street == 0) {
        SizeList l = parse_size_list(donk, false, true);
        if (!l.ok()) diag(2, dv->line, sp + "/0/bet", "#FlopConfig.DonkBetSize: " + l.error);
        ob = donk;
        diag(0, dv->line, sp + "/0/bet",
             "#FlopConfig.DonkBetSize read as OOP's flop bet sizes (#FlopConfig.BetSize is empty)");
      } else if (!donk.empty()) {
        diag(1, dv->line, "",
             "#FlopConfig.DonkBetSize ignored: OOP's flop bet sizes are #FlopConfig.BetSize (a postflop spot "
             "has no separate flop donk bet)");
      }
    } else if (st > first_street) {
      if (!donk.empty()) {
        SizeList l = parse_size_list(donk, false, true);
        if (!l.ok())
          diag(2, dv->line, "/tree/sizes/donk/" + std::string(kStreetNames[st]),
               "#" + oc + "DonkBetSize: " + l.error);
      }
      // Pio: no donk sizes = OOP does not lead after calling ("none"); ours: "" = OOP's regular bet sizes.
      sizes["donk"][kStreetNames[st]] = donk.empty() ? "none" : donk;
    } else if (!donk.empty()) {
      diag(0, dv->line, "", "#" + oc + "DonkBetSize ignored: no previous street in the tree");
    }
    if (st < first_street) continue;
    json e0 = {{"seat", ids[0]}, {"bet", ob}, {"raise", orr}},
         e1 = {{"seat", ids[1]}, {"bet", ib}, {"raise", irr}};
    sizes[kStreetNames[st]] = json::array({e0, e1});
  }
  bool any_add = false, all_d3 = true;
  for (int st = first_street; st < 3; ++st) {
    any_add = any_add || add[st][0] || add[st][1];
    all_d3 = all_d3 && d3[st];
  }
  for (int st = first_street; st < 3; ++st) {
    json& arr = sizes[kStreetNames[st]];
    for (int p = 0; p < 2; ++p)
      if (any_add && !add[st][p]) arr[size_t(p)]["add_allin"] = false;
    if (!all_d3 && d3[st]) arr[1]["dont_3bet"] = true;
  }
  t["sizes"] = sizes;
  t["dont_3bet"] = all_d3;
  if (auto n = want_num("AllinThreshold")) {
    if (*n < 0 || *n > 100)
      diag(2, kv["AllinThreshold"].line, "/tree/allin_threshold_pct_stack", "#AllinThreshold: must be 0-100");
    else if (*n < 100)
      t["allin_threshold_pct_stack"] = *n;  // 100% never triggers: same as off
  }
  const auto add_max = want_num("AddAllinOnlyIfLessThanThisTimesThePot");
  if (any_add) {
    t["add_allin"] = json::object();
    if (add_max) t["add_allin"]["max_pot_pct"] = *add_max;
  }
  if (auto n = want_num("MinimumBetsize"); n && *n > 0) t["min_bet"] = *n;
  {
    const auto use = want_bool("UseUnifiedBetAfterRaise");
    const Val* v = get("UnifiedBetAfterRaise");
    const std::string s = v ? trim(v->value) : "";
    if (use.value_or(false)) {
      SizeList lb = parse_size_list(s, false, true), lr = parse_size_list(s, true, true);
      if (!lr.ok())
        diag(2, v ? v->line : 0, "/tree/one_size_after_raise/raise", "#UnifiedBetAfterRaise: " + lr.error);
      t["one_size_after_raise"] = {{"bet", lb.ok() ? s : ""}, {"raise", s}};
      if (!lb.ok() && lr.ok())
        diag(1, v ? v->line : 0, "/tree/one_size_after_raise/bet",
             "#UnifiedBetAfterRaise: \"" + s + "\" is raise-only; bets after a raise use no size");
    } else if (!s.empty()) {
      diag(0, v->line, "", "#UnifiedBetAfterRaise not used: #UseUnifiedBetAfterRaise is False");
    }
  }
  {
    const bool ip_bet = want_bool("ForceIPBet").value_or(false),
               oop_bet = want_bool("ForceOOPBet").value_or(false);
    if (ip_bet && oop_bet)
      diag(1, kv["ForceIPBet"].line, "/tree/force_flop",
           "#ForceIPBet and #ForceOOPBet both set: OOP bet is forced");
    t["force_flop"] = oop_bet ? "oop_bet" : ip_bet ? "oop_check_ip_bet" : "none";
  }
  {
    const auto enabled = want_bool("CapEnabled");
    const auto cap = want_num("Cap");
    const Val* mode = get("CapMode");
    std::string m = mode ? trim(mode->value) : "NoLimit";
    if (m != "NoLimit" && m != "Limit") {
      diag(1, mode->line, "/tree/cap_mode", "#CapMode: \"" + m + "\" read as NoLimit");
      m = "NoLimit";
    }
    // The text is no-limit only; a pot-limit base spot (PL3; plo.md §5.2) keeps its limit, so its NoLimit cap mode
    // (also the text's default when it has no CapMode line) is written as "max": "nl" is refused under pot-limit.
    const json* game = member(spot, "game");
    const json* lim = game ? member(*game, "limit") : nullptr;
    const bool pot_limit = lim && lim->is_string() && *lim == "pl";
    if (pot_limit && m == "NoLimit" && mode)
      diag(0, mode->line, "/tree/cap_mode",
           "#CapMode: NoLimit read as \"max\": the spot is pot-limit, where the last raise is the maximum raise");
    t["cap_mode"] = m == "Limit" ? "limit" : pot_limit ? "max" : "nl";
    if (enabled.value_or(false)) {
      if (!cap || *cap < 1 || *cap != std::floor(*cap)) {
        diag(2, kv.count("Cap") ? kv["Cap"].line : kv["CapEnabled"].line, "/tree/raise_cap",
             "#Cap: expected a whole number of bets >= 1");
      } else {  // Pio counts bets per street (the opening bet included); raise_cap counts raises.
        const int rc = int(*cap) - 1;
        t["raise_cap"] = json::array({rc, rc, rc});
      }
    }
  }
  for (const char* k : {"RemovedLines", "ExtraLines"})
    if (const Val* v = get(k); v && !trim(v->value).empty())
      diag(1, v->line, "/tree/edits",
           std::string("#") + k + " not imported into tree.edits");
  {
    const auto en = want_bool("Rake.Enabled");
    const auto frac = want_num("Rake.Fraction");
    const auto cap = want_num("Rake.Cap");
    json rake = {{"pct", 0}};
    if (en.value_or(false) && frac && *frac > 0) {
      rake["pct"] = std::round(*frac * 100 * 1e9) / 1e9;  // 0.07 * 100 = 7.000000000000001
      if (cap && *cap > 0)
        rake["cap"] = *cap;
      else
        diag(0, kv.count("Rake.Cap") ? kv["Rake.Cap"].line : 0, "/game/rake/cap",
             "rake cap 0 read as no cap");
    }
    if (!spot["game"].is_object()) spot["game"] = json::object();
    spot["game"]["rake"] = rake;
  }
  for (const auto& [k, v] : kv)
    if (!used.count(k)) diag(1, v.line, "", "#" + k + ": unknown key, ignored");
  spot["tree"] = t;
  r.spot_json = canonical(spot);
  return r;
}

// ---------------------------------------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------------------------------------
PioExport export_pio_config(const std::string& spot_json) {
  PioExport r;
  CheckResult c = check(spot_json);
  if (const api::Diagnostic* e = c.first_error()) {
    r.status = {c.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, e->message, e->pointer};
    r.diagnostics = c.diagnostics;
    return r;
  }
  const json n = json::parse(c.normalized_json);
  // The configuration text is hold'em only (PL4b): a PLO spot's ranges and hands have no form in it.
  if (const json* var = member(n["game"], "variant"); var && *var != "nlhe") {
    r.status = {api::Code::kInvalidArgument,
                "the tree configuration text is hold'em only: a " + var->get<std::string>() +
                    " spot cannot be exported",
                "/game/variant"};
    r.diagnostics.push_back({2, "/game/variant", r.status.message, 0});
    return r;
  }
  // The configuration text has no pot-limit betting (PL3): refuse rather than write a no-limit tree.
  if (const json* lim = member(n["game"], "limit"); lim && *lim != "nl") {
    r.status = {api::Code::kInvalidArgument,
                "the tree configuration text is no-limit only: a pot-limit spot cannot be exported", "/game/limit"};
    r.diagnostics.push_back({2, "/game/limit", r.status.message, 0});
    return r;
  }
  const auto ids = seat_ids(n);
  const json& t = n["tree"];
  std::vector<std::string> out;
  auto line = [&](const std::string& k, const std::string& v) {
    out.push_back("#" + k + "#" + v);
    return int(out.size());
  };
  auto diag = [&](int sev, int ln, const std::string& ptr, const std::string& msg) {
    r.diagnostics.push_back({sev, ptr, msg, ln});
  };
  auto b = [](bool x) { return std::string(x ? "True" : "False"); };
  line("TreeBuilding", "V2");
  const json& seats = n["seats"];
  line("Range0", seats[0]["range"].get<std::string>());
  line("Range1", seats[1]["range"].get<std::string>());
  {
    const std::string bd = n["start"]["board"];
    std::string spaced;
    for (size_t i = 0; i < bd.size(); i += 2) spaced += (i ? " " : "") + bd.substr(i, 2);
    line("Board", spaced);
  }
  const double pot = n["start"]["pot"];
  {
    const int ln = line("Pot", fmt(pot));
    if (std::fabs(seats[0]["committed"].get<double>() - pot / 2) > 1e-9 ||
        std::fabs(seats[1]["committed"].get<double>() - pot / 2) > 1e-9)
      diag(0, ln, "/seats/0/committed",
           "committed amounts are not part of the configuration text: only the pot is written");
  }
  const double eff = std::min(seats[0]["stack"].get<double>(), seats[1]["stack"].get<double>());
  line("EffectiveStacks", fmt(eff));
  if (const json* th = member(t, "allin_threshold_pct_stack")) {
    line("AllinThreshold", fmt(*th));
  } else {
    diag(0, line("AllinThreshold", "100"), "/tree/allin_threshold_pct_stack",
         "no all-in threshold: written as 100 (never triggers)");
  }
  const json* aa = member(t, "add_allin");
  if (aa && member(*aa, "max_pot_pct")) {
    line("AddAllinOnlyIfLessThanThisTimesThePot", fmt((*aa)["max_pot_pct"]));
  } else if (aa) {
    diag(0, line("AddAllinOnlyIfLessThanThisTimesThePot", "100000"), "/tree/add_allin/max_pot_pct",
         "no all-in limit: written as 100000% of the pot");
  } else {
    line("AddAllinOnlyIfLessThanThisTimesThePot", "500");
  }
  line("MinimumBetsize", member(t, "min_bet") ? fmt(t["min_bet"]) : "0");
  {
    const json* os = member(t, "one_size_after_raise");
    line("UseUnifiedBetAfterRaise", b(os != nullptr));
    std::string s;
    if (os) {
      const std::string bt = (*os)["bet"], rt = (*os)["raise"];
      std::vector<std::string> dropped;
      const std::string pr = pio_text(parse_size_list(rt, true, false).items, &dropped);
      const std::string pb = pio_text(parse_size_list(bt, false, false).items, &dropped);
      s = rt.empty() ? pb : pr;
      const int ln = int(out.size()) + 1;
      if (bt != rt && !bt.empty() && !rt.empty())
        diag(1, ln, "/tree/one_size_after_raise",
             "the configuration text has one list for bets and raises after a raise: wrote the raise list");
      for (const auto& d : dropped)
        diag(1, ln, "/tree/one_size_after_raise",
             "size " + d + " has no form in the configuration text: left out");
    }
    line("UnifiedBetAfterRaise", s);
  }
  const std::string ff = t["force_flop"];
  line("ForceIPBet", b(ff == "oop_check_ip_bet"));
  line("ForceOOPBet", b(ff == "oop_bet"));
  {
    const json* rc = member(t, "raise_cap");
    int cap = -1;
    bool mixed = false;
    if (rc)
      for (const json& x : *rc) {
        const int v = x.is_null() ? -1 : x.get<int>();
        if (cap >= 0 && v != cap) mixed = true;
        if (v >= 0 && (cap < 0 || v > cap)) cap = v;
        if (v < 0) mixed = true;
      }
    const int ln = line("Cap", std::to_string(cap >= 0 ? cap + 1 : 3));
    if (mixed && cap >= 0)
      diag(1, ln, "/tree/raise_cap",
           "the configuration text has one cap for all streets: wrote " + std::to_string(cap + 1) + " bets");
    line("CapEnabled", b(cap >= 0));
    line("CapMode", t["cap_mode"] == "limit" ? "Limit" : "NoLimit");
  }
  const int rl_ln = line("RemovedLines", "");
  line("ExtraLines", "");
  if (const json* ed = member(t, "edits"); ed && ed->is_array() && !ed->empty())
    diag(1, rl_ln, "/tree/edits", "tree edits have no form in the configuration text: left out");
  const int first = n["start"]["street"] == "flop" ? 0 : n["start"]["street"] == "turn" ? 1 : 2;
  const json& sz = t["sizes"];
  // Effective Pio flags.
  auto entry = [&](int st, int p) -> const json* {
    if (st < first) return nullptr;
    for (const json& e : sz[kStreetNames[st]])
      if (e["seat"] == ids[p]) return &e;
    return nullptr;
  };
  auto sizes_text = [&](const std::string& engine, bool raise, const std::string& ptr, int ln) {
    std::vector<std::string> dropped;
    const std::string s = pio_text(parse_size_list(engine, raise, false).items, &dropped);
    for (const auto& d : dropped)
      diag(1, ln, ptr, "size " + d + " has no form in the configuration text: left out");
    return s;
  };
  for (int p = 0; p < 2; ++p) {
    for (int st = 0; st < 3; ++st) {
      const std::string pre = std::string(kPioStreet[st]) + (p == 0 ? "Config." : "ConfigIP.");
      const std::string ptr = std::string("/tree/sizes/") + kStreetNames[st];
      const json* e = entry(st, p);
      const int ln = int(out.size()) + 1;
      line(pre + "BetSize", e ? sizes_text((*e)["bet"], false, ptr, ln) : "");
      line(pre + "RaiseSize", e ? sizes_text((*e)["raise"], true, ptr, ln + 1) : "");
      const bool add = e && aa && !(member(*e, "add_allin") && !(*e)["add_allin"].get<bool>());
      line(pre + "AddAllin", b(add));
      if (p == 0) {
        std::string d;
        const json* dk = member(sz, "donk");
        if (st > first && dk && member(*dk, kStreetNames[st])) {
          const std::string v = (*dk)[kStreetNames[st]];
          const int dl = int(out.size()) + 1;
          if (v == "none") {
            d = "";
          } else if (v.empty()) {
            d = e ? sizes_text((*e)["bet"], false, ptr, dl) : "";
            diag(0, dl, "/tree/sizes/donk/" + std::string(kStreetNames[st]),
                 "OOP leads with its regular bet sizes: written as donk sizes");
          } else {
            d = sizes_text(v, false, "/tree/sizes/donk/" + std::string(kStreetNames[st]), dl);
          }
        }
        line(pre + "DonkBetSize", d);
      } else {
        const bool d3 =
            e && (t["dont_3bet"].get<bool>() || (member(*e, "dont_3bet") && (*e)["dont_3bet"].get<bool>()));
        line(pre + "Dont3bet", b(d3));
      }
    }
  }
  {
    const json& rake = n["game"]["rake"];
    const double pct = rake["pct"];
    // UA5: cap tiers (by players who saw the flop) are written as the one cap they give a heads-up pot.
    const std::optional<double> cap = c.hu->rake_cap;
    line("Rake.Cap", cap ? fmt(*cap) : "0");
    if (member(rake, "cap_tiers"))
      diag(0, int(out.size()), "/game/rake/cap_tiers", "cap tiers: written as the cap for two players who saw the flop");
    line("Rake.Fraction", fmt(pct / 100));
    line("Rake.Enabled", b(pct > 0));
    if (pct > 0 && !cap)
      diag(0, int(out.size()) - 2, "/game/rake/cap", "no rake cap: written as 0");
  }
  for (const char* k : {"add_allin_spr", "force_allin_spr", "merging"})
    if (t[k].get<double>() != 0)
      diag(1, 0, std::string("/tree/") + k,
           std::string(k) + " = " + fmt(t[k]) +
               " has no equivalent in the configuration text: the tree it describes differs");
  for (const std::string& l : out) r.text += l + "\n";
  return r;
}

}  // namespace gs::spot
