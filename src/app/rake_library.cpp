#include "app/rake_library.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <nlohmann/json.hpp>

#include "app/file_io.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

constexpr double kEps = 1e-9;
constexpr const char* kSchema = "isolver.rake/1";

const json* member_of(const json& o, const char* k) {
  if (!o.is_object()) return nullptr;
  const auto it = o.find(k);
  return it == o.end() || it->is_null() ? nullptr : &*it;
}

// A number in the fewest digits (at most 4 decimals): 5 -> "5", 0.6 -> "0.6", 4.25 -> "4.25".
std::string num(double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.4f", v);
  std::string s = buf;
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s == "-0" ? "0" : s;
}

// Chips of a cap in big blinds, without the noise of binary fractions (0.6 x 100 = 60, not 60.000000000000007).
double chips(double cap_bb, double bb) { return std::round(cap_bb * bb * 1e6) / 1e6; }
double in_bb(double chips, double bb) { return std::round(chips / bb * 1e9) / 1e9; }

bool same_cap(const std::optional<double>& a, const std::optional<double>& b) {
  if (a.has_value() != b.has_value()) return false;
  return !a || std::fabs(*a - *b) <= kEps * std::max(1.0, std::fabs(*a));
}

std::string lower(std::string_view s) {
  std::string o(s);
  for (char& c : o) c = char(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

RakeStructure make(std::string name, double pct, std::optional<double> cap, RakeTierBasis by = RakeTierBasis::kDealt,
                   std::vector<RakeTierRow> tiers = {}) {
  RakeStructure s;
  s.name = std::move(name);
  s.pct = pct;
  s.cap_bb = cap;
  s.by = by;
  s.tiers = std::move(tiers);
  s.builtin = true;
  return s;
}

json structure_json(const RakeStructure& s) {
  json o = {{"name", s.name}, {"pct", s.pct}, {"no_flop_no_drop", s.no_flop_no_drop}};
  o["cap_bb"] = s.cap_bb ? json(*s.cap_bb) : json(nullptr);
  if (!s.tiers.empty()) {
    json t = json::array();
    for (const RakeTierRow& r : s.tiers) t.push_back({{"players_gte", r.players_gte}, {"cap_bb", r.cap_bb}});
    o["tiers"] = {{"by", s.by == RakeTierBasis::kSawFlop ? "saw_flop" : "dealt"}, {"rows", t}};
  }
  return o;
}

std::optional<RakeStructure> structure_of(const json& o) {
  if (!o.is_object()) return std::nullopt;
  RakeStructure s;
  const json* n = member_of(o, "name");
  if (!n || !n->is_string()) return std::nullopt;
  s.name = n->get<std::string>();
  if (const json* p = member_of(o, "pct")) {
    if (!p->is_number()) return std::nullopt;
    s.pct = p->get<double>();
  }
  if (const json* c = member_of(o, "cap_bb")) {
    if (!c->is_number()) return std::nullopt;
    s.cap_bb = c->get<double>();
  }
  if (const json* f = member_of(o, "no_flop_no_drop")) {
    if (!f->is_boolean()) return std::nullopt;
    s.no_flop_no_drop = f->get<bool>();
  }
  if (const json* t = member_of(o, "tiers")) {
    const json* by = member_of(*t, "by");
    const json* rows = member_of(*t, "rows");
    if (!by || !by->is_string() || !rows || !rows->is_array()) return std::nullopt;
    if (*by != "dealt" && *by != "saw_flop") return std::nullopt;
    s.by = *by == "saw_flop" ? RakeTierBasis::kSawFlop : RakeTierBasis::kDealt;
    for (const json& r : *rows) {
      const json* g = member_of(r, "players_gte");
      const json* c = member_of(r, "cap_bb");
      if (!g || !g->is_number_integer() || !c || !c->is_number()) return std::nullopt;
      s.tiers.push_back({g->get<int>(), c->get<double>()});
    }
  }
  return s;
}

// The player counts a segment covers, in words: "heads-up", "for 4 players", "for 3-4 players", "for 5+".
std::string players_text(int lo, int hi, bool open_end) {
  if (open_end) return lo <= kMinRakeTierPlayers ? "for any number of players" : "for " + std::to_string(lo) + "+";
  if (lo == hi) return lo == 2 ? "heads-up" : "for " + std::to_string(lo) + " players";
  return "for " + std::to_string(lo) + "-" + std::to_string(hi) + " players";
}

}  // namespace

// ---- Structures ---------------------------------------------------------------------------------------------

std::string validate_rake(const RakeStructure& s) {
  if (!std::isfinite(s.pct) || s.pct < 0 || s.pct > 100) return "the rake must be from 0 to 100%";
  if (s.cap_bb && !(std::isfinite(*s.cap_bb) && *s.cap_bb >= 0)) return "the cap must be 0 bb or more (empty: no cap)";
  if (int(s.tiers.size()) > kMaxRakeTierRows) return "at most " + std::to_string(kMaxRakeTierRows) + " tiers";
  int prev = 0;
  for (size_t i = 0; i < s.tiers.size(); ++i) {
    const RakeTierRow& t = s.tiers[i];
    const std::string row = "tier " + std::to_string(i + 1) + ": ";
    if (t.players_gte < kMinRakeTierPlayers || t.players_gte > kMaxRakeTierPlayers)
      return row + "players from " + std::to_string(kMinRakeTierPlayers) + " to " + std::to_string(kMaxRakeTierPlayers);
    if (t.players_gte <= prev)
      return row + "the player counts must go up (" + std::to_string(t.players_gte) + " after " + std::to_string(prev) + ")";
    if (!(std::isfinite(t.cap_bb) && t.cap_bb >= 0)) return row + "the cap must be 0 bb or more";
    prev = t.players_gte;
  }
  return {};
}

bool same_rake(const RakeStructure& a, const RakeStructure& b) {
  if (std::fabs(a.pct - b.pct) > kEps || a.no_flop_no_drop != b.no_flop_no_drop || !same_cap(a.cap_bb, b.cap_bb))
    return false;
  if (a.tiers.size() != b.tiers.size()) return false;
  if (!a.tiers.empty() && a.by != b.by) return false;
  for (size_t i = 0; i < a.tiers.size(); ++i)
    if (a.tiers[i].players_gte != b.tiers[i].players_gte || !same_cap(a.tiers[i].cap_bb, b.tiers[i].cap_bb))
      return false;
  return true;
}

std::optional<double> rake_cap_for(const RakeStructure& s, int count) {
  std::optional<double> c = s.cap_bb;
  for (const RakeTierRow& t : s.tiers)
    if (t.players_gte <= count) c = t.cap_bb;
  return c;
}

std::string rake_summary(const RakeStructure& s) {
  if (!(s.pct > 0)) return "No rake";
  std::string t = num(s.pct) + "%";
  auto cap_text = [](const std::optional<double>& c) { return c ? num(*c) + " bb" : std::string("no cap"); };
  if (s.tiers.empty()) {
    t += s.cap_bb ? ", cap " + cap_text(s.cap_bb) : ", no cap";
  } else {
    // Segments of player counts 2..10 with one cap each: below the first tier the cap, then each tier.
    struct Seg {
      int lo, hi;
      std::optional<double> cap;
    };
    std::vector<Seg> segs;
    if (s.tiers.front().players_gte > kMinRakeTierPlayers)
      segs.push_back({kMinRakeTierPlayers, s.tiers.front().players_gte - 1, s.cap_bb});
    for (size_t i = 0; i < s.tiers.size(); ++i) {
      const int hi = i + 1 < s.tiers.size() ? s.tiers[i + 1].players_gte - 1 : kMaxRakeTierPlayers;
      segs.push_back({s.tiers[i].players_gte, hi, s.tiers[i].cap_bb});
    }
    for (size_t i = 0; i < segs.size(); ++i) {
      const bool last = i + 1 == segs.size();
      const bool open_end = last && segs[i].lo < kMaxRakeTierPlayers;
      std::string c = cap_text(segs[i].cap);
      if (i == 0 && segs[i].cap) c = "cap " + c;
      t += ", " + c + " " + players_text(segs[i].lo, segs[i].hi, open_end);
    }
    t += s.by == RakeTierBasis::kSawFlop ? " (players who saw the flop)" : " (players dealt in)";
  }
  if (s.no_flop_no_drop) {
    t += ", no flop no drop";
  } else {
    t += ", preflop pots raked too";
    // Nobody saw the flop of a pot that ends preflop: tiers by players at the flop never apply to it, the cap does
    // (spot_v2.md §4); tiers by players dealt in count the table as for any pot.
    if (!s.tiers.empty() && s.by == RakeTierBasis::kSawFlop) t += std::string(" (") + (s.cap_bb ? "cap " : "") + cap_text(s.cap_bb) + ")";
  }
  return t;
}

std::string rake_json(const RakeStructure& s, double bb) {
  json r = {{"pct", s.pct}};
  if (s.cap_bb) r["cap"] = chips(*s.cap_bb, bb);
  if (!s.no_flop_no_drop) r["no_flop_no_drop"] = false;
  if (!s.tiers.empty()) {
    json t = json::array();
    for (const RakeTierRow& x : s.tiers) t.push_back({{"players_gte", x.players_gte}, {"cap", chips(x.cap_bb, bb)}});
    r["cap_tiers"] = {{"by", s.by == RakeTierBasis::kSawFlop ? "saw_flop" : "dealt"}, {"tiers", t}};
  }
  return r.dump();
}

std::optional<RakeStructure> rake_from_json(std::string_view text, double bb) {
  if (!(bb > 0)) return std::nullopt;
  const json r = json::parse(text, nullptr, false);
  if (!r.is_object()) return std::nullopt;
  RakeStructure s;
  if (const json* p = member_of(r, "pct")) {
    if (!p->is_number()) return std::nullopt;
    s.pct = p->get<double>();
  }
  if (const json* c = member_of(r, "cap")) {
    if (!c->is_number()) return std::nullopt;
    s.cap_bb = in_bb(c->get<double>(), bb);
  }
  if (const json* f = member_of(r, "no_flop_no_drop")) {
    if (!f->is_boolean()) return std::nullopt;
    s.no_flop_no_drop = f->get<bool>();
  }
  if (const json* ct = member_of(r, "cap_tiers")) {
    const json* by = member_of(*ct, "by");
    const json* ts = member_of(*ct, "tiers");
    if (!by || !by->is_string() || (*by != "dealt" && *by != "saw_flop") || !ts || !ts->is_array())
      return std::nullopt;
    s.by = *by == "saw_flop" ? RakeTierBasis::kSawFlop : RakeTierBasis::kDealt;
    for (const json& t : *ts) {
      const json* g = member_of(t, "players_gte");
      const json* c = member_of(t, "cap");
      if (!g || !g->is_number() || !c || !c->is_number()) return std::nullopt;
      const double gv = g->get<double>();
      if (gv != std::floor(gv)) return std::nullopt;
      s.tiers.push_back({int(gv), in_bb(c->get<double>(), bb)});
    }
  }
  return s;
}

std::optional<RakeStructure> spot_rake(std::string_view text) {
  json j = json::parse(text, nullptr, false);
  if (!j.is_object()) return std::nullopt;
  if (const json* sp = member_of(j, "spot"); sp && sp->is_object()) j = *sp;
  double bb = 1;
  const json* game = member_of(j, "game");
  if (game && !game->is_object()) return std::nullopt;
  if (const json* b = game ? member_of(*game, "bb") : nullptr; b && b->is_number() && b->get<double>() > 0)
    bb = b->get<double>();
  const json* rake = game ? member_of(*game, "rake") : nullptr;
  if (!rake) return RakeStructure{};
  return rake_from_json(rake->dump(), bb);
}

FlatRake heads_up_rake(const RakeStructure& s, int dealt, double bb) {
  FlatRake r;
  r.pct = s.pct;
  const int count = s.by == RakeTierBasis::kSawFlop ? 2 : std::clamp(dealt, 2, kMaxRakeTierPlayers);
  if (const std::optional<double> c = rake_cap_for(s, count)) r.cap_chips = chips(*c, bb);
  return r;
}

std::optional<std::string> with_flat_rake(std::string_view text, const FlatRake& r) {
  using ojson = nlohmann::ordered_json;
  ojson doc = ojson::parse(text, nullptr, false);
  if (!doc.is_object()) return std::nullopt;
  ojson* spot = &doc;
  if (const auto sp = doc.find("spot"); sp != doc.end() && sp->is_object()) spot = &*sp;
  ojson& game = (*spot)["game"];
  if (!game.is_object()) return std::nullopt;
  ojson rake = game.contains("rake") && game["rake"].is_object() ? game["rake"] : ojson::object();
  rake["pct"] = r.pct;
  rake["cap"] = r.cap_chips ? ojson(*r.cap_chips) : ojson(nullptr);
  rake.erase("cap_tiers");
  game["rake"] = rake;
  return doc.dump();
}

const std::vector<RakeStructure>& builtin_rake_structures() {
  static const std::vector<RakeStructure> k = [] {
    std::vector<RakeStructure> v;
    v.push_back(make("None (rake-free)", 0, std::nullopt));
    v.push_back(make("5%, cap 4bb (50NL)", 5, 4.0));
    v.push_back(make("5%, cap 0.6bb (500NL)", 5, 0.6));
    // Examples of the two kinds of tiers (not any site's numbers): copy one and enter a site's own.
    v.push_back(make("Example: cap by players dealt in", 5, 1.0, RakeTierBasis::kDealt, {{3, 2.0}, {5, 3.0}}));
    v.push_back(make("Example: cap by players who saw the flop", 5, 1.5, RakeTierBasis::kSawFlop, {{3, 2.5}, {4, 3.0}}));
    return v;
  }();
  return k;
}

// ---- The library ----------------------------------------------------------------------------------------------

RakeLibrary::RakeLibrary(std::filesystem::path file) : file_(std::move(file)) {}

std::optional<std::vector<RakeStructure>> RakeLibrary::parse(std::string_view text, std::string* error, int* skipped,
                                                              std::vector<std::string>* rejected) {
  const json j = json::parse(text, nullptr, false);
  if (!j.is_object() || !j.contains("structures") || !j["structures"].is_array()) {
    if (error) *error = "rake library: not an " + std::string(kSchema) + " file";
    return std::nullopt;
  }
  std::vector<RakeStructure> out;
  int bad = 0;
  for (const json& e : j["structures"]) {
    std::optional<RakeStructure> s = structure_of(e);
    const bool dup = s && std::any_of(out.begin(), out.end(), [&](const RakeStructure& x) {
                       return lower(x.name) == lower(s->name);
                     });
    // A user structure named as a built-in one (a newer build's built-in, say) stays in the built-in's shadow: not
    // listed, so the names stay unique (load() keeps it in the file).
    const bool builtin_name = s && std::any_of(builtin_rake_structures().begin(), builtin_rake_structures().end(),
                                               [&](const RakeStructure& b) { return lower(b.name) == lower(s->name); });
    if (!s || s->name.empty() || !validate_rake(*s).empty() || dup || builtin_name) {
      ++bad;
      if (rejected) rejected->push_back(e.dump());
      continue;
    }
    out.push_back(std::move(*s));
  }
  if (skipped) *skipped = bad;
  return out;
}

bool RakeLibrary::load(std::string* error) {
  user_.clear();
  kept_.clear();
  unreadable_ = false;
  ++revision_;
  std::error_code ec;
  if (file_.empty() || !std::filesystem::exists(file_, ec)) return true;
  std::string why;
  const std::optional<std::string> text = read_file(file_, &why);
  std::optional<std::vector<RakeStructure>> v;
  int skipped = 0;
  if (text) v = parse(*text, &why, &skipped, &kept_);
  if (!v) {
    // Never written over: the user's structures may be in there (a hand edit gone wrong, say).
    unreadable_ = true;
    kept_.clear();
    if (error)
      *error = why + ". " + file_.filename().string() + " is kept as it is; saving a structure first renames it to " +
               backup_path().filename().string();
    return false;
  }
  user_ = std::move(*v);
  if (skipped > 0 && error)
    *error = std::to_string(skipped) + " rake structure(s) could not be read or are named as a built-in one: not "
             "listed, but kept in the file";
  return true;
}

std::filesystem::path RakeLibrary::backup_path() const {
  const std::string stem = file_.stem().string(), ext = file_.extension().string();
  std::error_code ec;
  for (int i = 1;; ++i) {
    const std::filesystem::path p =
        file_.parent_path() / (stem + ".unreadable" + (i == 1 ? std::string() : "-" + std::to_string(i)) + ext);
    if (!std::filesystem::exists(p, ec)) return p;
  }
}

bool RakeLibrary::save(std::string* error, std::string* note) {
  if (file_.empty()) return true;
  std::error_code ec;
  std::filesystem::create_directories(file_.parent_path(), ec);
  if (unreadable_ && std::filesystem::exists(file_, ec)) {
    const std::filesystem::path bak = backup_path();
    std::filesystem::rename(file_, bak, ec);
    if (ec) {
      if (error)
        *error = file_.filename().string() + " could not be read and could not be moved aside (" + ec.message() +
                 "): not saved, the file is kept as it is";
      return false;
    }
    if (note) *note = "the unreadable " + file_.filename().string() + " was kept as " + bak.filename().string();
  }
  unreadable_ = false;
  return write_file_atomic(file_, to_json(), error);
}

std::string RakeLibrary::to_json() const {
  json a = json::array();
  for (const RakeStructure& s : user_) a.push_back(structure_json(s));
  for (const std::string& k : kept_) a.push_back(json::parse(k));  // entries load() could not list, as they were
  return json({{"schema", kSchema}, {"structures", a}}).dump(2) + "\n";
}

std::vector<RakeStructure> RakeLibrary::all() const {
  std::vector<RakeStructure> v = builtin_rake_structures();
  v.insert(v.end(), user_.begin(), user_.end());
  return v;
}

const RakeStructure* RakeLibrary::find(std::string_view name) const {
  const std::string n = lower(name);
  for (const RakeStructure& b : builtin_rake_structures())
    if (lower(b.name) == n) return &b;
  for (const RakeStructure& u : user_)
    if (lower(u.name) == n) return &u;
  return nullptr;
}

const RakeStructure* RakeLibrary::match(const RakeStructure& r) const {
  for (const RakeStructure& b : builtin_rake_structures())
    if (same_rake(b, r)) return &b;
  for (const RakeStructure& u : user_)
    if (same_rake(u, r)) return &u;
  return nullptr;
}

std::string RakeLibrary::put(RakeStructure s, std::string_view replace) {
  // Names: trimmed, not empty, not a built-in's, unique among the user's.
  while (!s.name.empty() && std::isspace(static_cast<unsigned char>(s.name.back()))) s.name.pop_back();
  while (!s.name.empty() && std::isspace(static_cast<unsigned char>(s.name.front()))) s.name.erase(s.name.begin());
  if (s.name.empty()) return "give the structure a name";
  if (s.name.size() > 80) return "the name is too long (80 characters at most)";
  for (const RakeStructure& b : builtin_rake_structures())
    if (lower(b.name) == lower(s.name)) return "\"" + b.name + "\" is a built-in structure: choose another name";
  if (std::string why = validate_rake(s); !why.empty()) return why;
  s.builtin = false;
  const std::string target = lower(replace.empty() ? std::string_view(s.name) : replace);
  auto it = std::find_if(user_.begin(), user_.end(), [&](const RakeStructure& u) { return lower(u.name) == target; });
  for (const RakeStructure& u : user_)
    if (lower(u.name) == lower(s.name) && (it == user_.end() || &u != &*it))
      return "another structure is named \"" + u.name + "\"";
  if (it != user_.end())
    *it = std::move(s);
  else
    user_.push_back(std::move(s));
  ++revision_;
  return {};
}

bool RakeLibrary::remove(std::string_view name) {
  const std::string n = lower(name);
  const auto it = std::find_if(user_.begin(), user_.end(), [&](const RakeStructure& u) { return lower(u.name) == n; });
  if (it == user_.end()) return false;
  user_.erase(it);
  ++revision_;
  return true;
}

}  // namespace gs::app
