// gs.spot/2 parser, checker, normalizer and HU compiler (E4; gs.spot/2 since MC0b). Pointers:
// schemas/diagnostics.md, spot_v2.md §8; normalization: spot_v2.md §7; semantics: docs/design/spot_adapter.md.
#include "spot/spot.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/variant.hpp"
#include "spot/json.hpp"
#include "spot/spot_key.hpp"

namespace gs::spot {

bool CheckResult::ok() const {
  return std::none_of(diagnostics.begin(), diagnostics.end(),
                      [](const api::Diagnostic& d) { return d.severity >= 2; });
}
const api::Diagnostic* CheckResult::first_error() const {
  for (const auto& d : diagnostics)
    if (d.severity >= 2) return &d;
  return nullptr;
}

namespace {

constexpr const char* kStreetNames[] = {"flop", "turn", "river"};

struct Ctx {
  api::DiagnosticVec& d;
  std::string prefix;
  int errors = 0;
  void add(int sev, const std::string& ptr, const std::string& msg) {
    d.push_back({sev, prefix + ptr, msg, 0});
    if (sev >= 2) ++errors;
  }
  void err(const std::string& ptr, const std::string& msg) { add(2, ptr, msg); }
  void warn(const std::string& ptr, const std::string& msg) { add(1, ptr, msg); }
  void info(const std::string& ptr, const std::string& msg) { add(0, ptr, msg); }
};

// Member value, or nullptr when absent or null (null == absent, schemas/README.md §3).
const json* member(const json& o, const char* k) {
  if (!o.is_object()) return nullptr;
  auto it = o.find(k);
  if (it == o.end() || it->is_null()) return nullptr;
  return &*it;
}

std::string fmt(double v) { return canonical_number(v); }

void unknown_keys(Ctx& c, const json& o, const std::string& ptr, std::initializer_list<const char*> allowed) {
  if (!o.is_object()) return;
  for (auto it = o.begin(); it != o.end(); ++it) {
    bool ok = false;
    for (const char* a : allowed) ok = ok || it.key() == a;
    if (!ok) c.err(ptr + "/" + pointer_token(it.key()), "unknown member \"" + it.key() + "\"");
  }
}

// Optional number with bounds; returns the value or `def`. Reports type / range errors at ptr.
double number(Ctx& c, const json& o, const char* key, const std::string& ptr, double def, double lo,
              bool lo_excl, double hi = INFINITY) {
  const json* v = member(o, key);
  if (!v) return def;
  if (!v->is_number()) {
    c.err(ptr, "must be a number");
    return def;
  }
  const double x = v->get<double>();
  if (!std::isfinite(x) || (lo_excl ? !(x > lo) : !(x >= lo)) || x > hi) {
    std::string range = lo_excl ? "> " + fmt(lo) : ">= " + fmt(lo);
    if (std::isfinite(hi)) range += " and <= " + fmt(hi);
    c.err(ptr, "must be " + range);
    return def;
  }
  return x;
}

// UA5: game.rake.cap_tiers {by: "dealt" | "saw_flop", tiers: [{players_gte, cap}]} (spot_v2.md §4), the poker
// core's RakeRule tiers: the last tier whose players_gte is at most the count replaces `cap`; none: `cap`.
struct CapTiersIn {
  bool by_saw_flop = false;
  std::vector<std::pair<int, double>> tiers;  // ascending players_gte, cap in the spot's chips
  std::optional<double> cap_for(std::optional<double> cap, int count) const {
    for (const auto& [gte, c] : tiers)
      if (gte <= count) cap = c;
    return cap;
  }
  json to_json() const {
    json t = json::array();
    for (const auto& [gte, c] : tiers) t.push_back({{"players_gte", gte}, {"cap", c}});
    return {{"by", by_saw_flop ? "saw_flop" : "dealt"}, {"tiers", t}};
  }
};

// Reads rake.cap_tiers (absent or null: nullopt, no diagnostic). Errors at the member that is wrong; a tier that can
// never apply to a spot of `seats` seats (players_gte above it) is a warning. nullopt on any error.
std::optional<CapTiersIn> read_cap_tiers(Ctx& c, const json& rake, const std::string& ptr, int seats) {
  const json* ct = member(rake, "cap_tiers");
  if (!ct) return std::nullopt;
  const int before = c.errors;
  if (!ct->is_object()) {
    c.err(ptr, "must be an object {by, tiers}");
    return std::nullopt;
  }
  unknown_keys(c, *ct, ptr, {"by", "tiers"});
  CapTiersIn out;
  const json* by = member(*ct, "by");
  if (!by)
    c.err(ptr + "/by", "missing: \"dealt\" (players dealt in) or \"saw_flop\" (players who saw the flop)");
  else if (!by->is_string() || (*by != "dealt" && *by != "saw_flop"))
    c.err(ptr + "/by", "must be \"dealt\" or \"saw_flop\"");
  else
    out.by_saw_flop = *by == "saw_flop";
  const json* tiers = member(*ct, "tiers");
  if (!tiers || !tiers->is_array()) {
    c.err(ptr + "/tiers", "missing or not an array of {players_gte, cap}");
  } else if (tiers->empty()) {
    c.err(ptr + "/tiers", "needs at least one tier (no tiers: leave cap_tiers out)");
  } else if (int(tiers->size()) > kMaxRakeTiers) {
    c.err(ptr + "/tiers", "at most " + std::to_string(kMaxRakeTiers) + " tiers");
  } else {
    int prev = 0;
    for (size_t i = 0; i < tiers->size(); ++i) {
      const json& t = (*tiers)[i];
      const std::string tp = ptr + "/tiers/" + std::to_string(i);
      if (!t.is_object()) {
        c.err(tp, "must be an object {players_gte, cap}");
        continue;
      }
      unknown_keys(c, t, tp, {"players_gte", "cap"});
      const json* g = member(t, "players_gte");
      int gte = 0;
      if (!g)
        c.err(tp + "/players_gte", "missing");
      else if (!g->is_number() || g->get<double>() != std::floor(g->get<double>()) || g->get<double>() < 2 ||
               g->get<double>() > 10)
        c.err(tp + "/players_gte", "must be a whole number of players from 2 to 10");
      else
        gte = int(g->get<double>());
      if (gte > 0 && gte <= prev)
        c.err(tp + "/players_gte", "tiers must be in strictly ascending players_gte (" + std::to_string(gte) +
                                       " follows " + std::to_string(prev) + ")");
      if (gte > 0 && seats > 0 && gte > seats)
        c.warn(tp + "/players_gte", "never applies: the spot has " + std::to_string(seats) + " seats");
      if (!member(t, "cap")) c.err(tp + "/cap", "missing (chips; a tier always has a cap)");
      const double cap = number(c, t, "cap", tp + "/cap", 0, 0, false);
      if (gte > 0) {
        out.tiers.push_back({gte, cap});
        prev = std::max(prev, gte);
      }
    }
  }
  if (c.errors > before) return std::nullopt;
  return out;
}

// Postflop-rooted spots (heads-up, three-way): every pot was seen by all `seats` seats, so tiers by players who saw
// the flop give one cap; tiers by players dealt in need a number the spot does not record: refused, with the way out.
// With a rake, a tier cap of 0 for this spot warns as a plain cap of 0 does (the spot is solved rake-free);
// *applied says whether a tier replaced `cap`.
std::optional<double> postflop_tier_cap(Ctx& c, const CapTiersIn& t, std::optional<double> cap, int seats,
                                        double pct, const std::string& ptr, bool* applied) {
  *applied = false;
  if (!t.by_saw_flop) {
    c.err(ptr + "/by", "a postflop spot does not record how many players were dealt in: use tiers by \"saw_flop\", "
                       "or set the cap of the table size (the tree tab's From structure picker)");
    return cap;
  }
  int tier = -1;
  for (size_t i = 0; i < t.tiers.size(); ++i)
    if (t.tiers[i].first <= seats) tier = int(i);
  if (tier < 0) return cap;
  *applied = true;
  const double tc = t.tiers[size_t(tier)].second;
  if (pct > 0 && tc == 0)
    c.warn(ptr + "/tiers/" + std::to_string(tier) + "/cap",
           "the tier for " + std::to_string(seats) + " players who saw the flop has cap 0, which means no rake: this "
           "spot is solved rake-free");
  return tc;
}

bool multiple_of(double v, double unit) {
  const double q = v / unit;
  return std::fabs(q - std::round(q)) <= 1e-9 * std::max(1.0, std::fabs(q));
}

int street_of(const std::string& s) {
  for (int i = 0; i < 3; ++i)
    if (s == kStreetNames[i]) return i;
  return -1;
}

std::string trim_lower(const std::string& s) {
  std::string o;
  for (char ch : s)
    if (!std::isspace(static_cast<unsigned char>(ch)))
      o += char(std::tolower(static_cast<unsigned char>(ch)));
  return o;
}

struct SeatIn {
  std::string id;
  double stack = 0;
  std::optional<double> committed;  // seats[].committed; nullopt = not given
};
struct SeatSizesIn {
  int index = -1;  // index in /tree/sizes/<street> (-1 = the seat has no entry)
  std::vector<SizeExpr> bet, raise;
  std::optional<bool> add_allin, dont_3bet;
};
struct DonkIn {
  bool given = false, none = false;
  std::vector<SizeExpr> sizes;
};
struct EditIn {
  TreeEdit::Op op = TreeEdit::Op::kAddSize;
  std::string engine_at;     // template path with optional "0:" / "1:" prefixes for actor checks
  std::string canonical_at;  // canonical template path without seat prefixes
  std::string note;
  std::vector<SizeExpr> size;  // kAddSize (1 item)
  std::string action;          // kRemoveAction
  bool has_bet = false, has_raise = false;
  std::vector<SizeExpr> bet, raise;  // kReplaceSizes
  std::string seat_id;               // "" = both seats
  int seat_idx = -1;                 // index into seats, or -1
  std::array<bool, 3> streets{true, true, true};
  TreeEdit::Scope scope = TreeEdit::Scope::kSubtree;
  int cap = 0;  // kRaiseCap
};

bool valid_seat_id_chars(std::string_view s) {
  if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
  for (char ch : s)
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '+') return false;
  return true;
}

bool valid_template_action(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  return is_removable_action_token(a);
}

// Parses a gs.spot/2 template_path into both an engine path (mapping seat prefixes to "0:" / "1:")
// and a canonical path (seat prefixes stripped). Returns an error message, empty when ok.
std::string parse_template_path(const std::string& path, bool hu, int oop,
                                const std::function<int(const std::string&)>& seat_index,
                                std::string& engine_out, std::string& canonical_out) {
  engine_out.clear();
  canonical_out.clear();
  if (path.empty()) return "template path must not be empty";
  if (path == "-") {
    engine_out = "-";
    canonical_out = "-";
    return {};
  }
  size_t pos = 0;
  for (;;) {
    const size_t slash = path.find('/', pos);
    const std::string_view step =
        std::string_view(path).substr(pos, slash == std::string::npos ? std::string_view::npos : slash - pos);
    if (step.empty()) return "empty step in template path \"" + path + "\"";
    std::string e_step, c_step;
    if (step == "D*") {
      e_step = c_step = "D*";
    } else if (step[0] == 'D' && step.find(':') == std::string_view::npos) {
      return "template paths use D* for chance steps, not \"" + std::string(step) + "\"";
    } else {
      std::string_view act = step;
      int eng_p = -1;
      if (const size_t colon = step.find(':'); colon != std::string_view::npos) {
        const std::string_view seat = step.substr(0, colon);
        act = step.substr(colon + 1);
        if (!valid_seat_id_chars(seat)) return "malformed seat prefix \"" + std::string(seat) + "\"";
        if (hu) {
          const int si = seat_index(std::string(seat));
          if (si < 0) return "unknown seat id \"" + std::string(seat) + "\"";
          if (oop >= 0) eng_p = (si == oop ? 0 : 1);
        }
      }
      if (!valid_template_action(act)) return "malformed action step \"" + std::string(step) + "\"";
      c_step = std::string(act);
      e_step = eng_p >= 0 ? (std::to_string(eng_p) + ":" + c_step) : c_step;
    }
    if (!engine_out.empty()) {
      engine_out += '/';
      canonical_out += '/';
    }
    engine_out += e_step;
    canonical_out += c_step;
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return {};
}

const char* edit_field_suffix(TreeEditError::Field f) {
  switch (f) {
    case TreeEditError::Field::kAt: return "/at";
    case TreeEditError::Field::kSize: return "/size";
    case TreeEditError::Field::kAction: return "/action";
    case TreeEditError::Field::kBet: return "/bet";
    case TreeEditError::Field::kRaise: return "/raise";
    case TreeEditError::Field::kCap: return "/cap";
    case TreeEditError::Field::kEdit: return "";
  }
  return "";
}

// game.limit (PL3; plo.md §2.1): "nl" | "pl"; absent = the variant's default (nlhe: no-limit). "fl" is reserved and
// rejected like any other string. Errors at /game/limit.
BetLimit parse_game_limit(Ctx& c, const json& game) {
  const json* l = member(game, "limit");
  if (!l) return BetLimit::kNoLimit;
  const std::optional<BetLimit> v = l->is_string() ? parse_limit(l->get_ref<const std::string&>()) : std::nullopt;
  if (!v) {
    c.err("/game/limit", l->is_string() && *l == "fl" ? "fixed-limit (\"fl\") is reserved and not supported"
                                                       : "must be \"nl\" (no-limit) or \"pl\" (pot-limit)");
    return BetLimit::kNoLimit;
  }
  return *v;
}

// tree.cap_mode (plo.md §5.2): "limit" (fold / call after the last allowed raise), "nl" (the last allowed raise is
// all-in; rejected under pot-limit, where an all-in is not always legal) or "max" (the last allowed raise is the
// maximum legal raise; under no-limit the same as "nl"). Returns true for "nl" / "max", `def` when absent.
bool parse_cap_mode(Ctx& c, const json& t, BetLimit limit, bool def) {
  const json* cm = member(t, "cap_mode");
  if (!cm) return def;
  if (!cm->is_string() || (*cm != "nl" && *cm != "limit" && *cm != "max")) {
    c.err("/tree/cap_mode", "must be \"nl\", \"limit\" or \"max\"");
    return def;
  }
  if (*cm == "nl" && limit == BetLimit::kPotLimit)
    c.err("/tree/cap_mode", "use \"max\": under pot-limit an all-in is not always legal, so the last raise cannot "
                            "be all-in");
  return *cm != "limit";
}

// Normalized cap_mode: "limit", else the limit's spelling of the maximum ("nl" under no-limit, so a no-limit spot
// keys as before; "max" under pot-limit).
const char* cap_mode_text(bool cap_max, BetLimit limit) {
  return !cap_max ? "limit" : limit == BetLimit::kPotLimit ? "max" : "nl";
}

// Largest geometric pot fraction a size `e` can reach on `street` (plo.md §5.3), from the spot root's pot and
// stack: on a later street the check-through line has the largest stack-to-pot ratio (every called bet or raise
// lowers it) and the fraction grows with it. The street count is bet_amounts()'s: a raise's n drops by the raises
// made before it on the street (the opening bet not counted), at most `max_prior_raises`.
double max_geometric_fraction(const SizeExpr& e, double pot, double stack, int street, bool raise,
                              int max_prior_raises) {
  int n = e.count > 0 ? e.count : 3 - street;
  if (raise) n -= max_prior_raises;
  n = std::max(n, 1);
  double f = (std::pow((pot + 2 * stack) / pot, 1.0 / n) - 1) / 2;
  if (e.num > 0) f = std::min(f, e.num / 100);
  return f;
}

// The geometric bound's view of a spot: the root's pot and stack (0 = unknown: no geometric check) and, per street,
// the most raises made before a raise sized from a list (-1 = no cap: as many as the stacks allow, so n can reach
// 1). With the cap mode "max" / "nl", the cap-th raise is the maximum, not a listed size.
struct GeoBound {
  double pot = 0, stack = 0;
  std::array<int, 3> max_prior{-1, -1, -1};
};
// `edit_caps`: the sum of the raise_cap edits' caps. An edit sets the cap at its node to the raises already made
// there (at most the cap in force) + its own cap, and edits can nest, so the sum bounds how far they lift a cap.
GeoBound geo_bound(double pot, double stack, const std::optional<std::array<int, 3>>& raise_cap, int edit_caps,
                   bool cap_max) {
  GeoBound g{pot, stack, {-1, -1, -1}};
  for (int st = 0; st < 3; ++st) {
    int cap = raise_cap ? (*raise_cap)[size_t(st)] : -1;
    if (cap >= 0) cap += edit_caps;
    if (cap >= 0) g.max_prior[size_t(st)] = std::max(cap - (cap_max ? 2 : 1), 0);
  }
  return g;
}

// Pot-limit diagnostics of one size list (plo.md §5.3) at `ptr` + "/<j>": N% above 100 and `e` that can exceed
// the pot are warnings (they are clamped to the pot-limit maximum), `a` an info (it plays as the maximum; `max`
// says so itself). The list is used on streets [`st_lo`, `st_hi`]; the `e` bound is the largest over them.
void pot_limit_size_diags(Ctx& c, const std::string& ptr, const std::vector<SizeExpr>& items, bool raise,
                          const GeoBound& g, int st_lo, int st_hi) {
  for (size_t j = 0; j < items.size(); ++j) {
    const SizeExpr& e = items[j];
    const std::string p = ptr + "/" + std::to_string(j);
    switch (e.kind) {
      case BetSize::Kind::kPotRelative:
        if (e.num > 100) c.warn(p, fmt(e.num) + "% is above the pot limit; it plays as pot");
        break;
      case BetSize::Kind::kGeometric:
        if (g.pot > 0 && g.stack > 0) {
          double f = 0;
          for (int st = st_lo; st <= st_hi; ++st) {
            const int prior = g.max_prior[size_t(st)] < 0 ? 1000 : g.max_prior[size_t(st)];
            f = std::max(f, max_geometric_fraction(e, g.pot, g.stack, st, raise, prior));
          }
          if (f > 1 + 1e-9)
            c.warn(p, "\"" + e.text + "\" can be above the pot limit here (up to " +
                          fmt(std::round(f * 1000) / 10) + "% of the pot); it plays as pot where it is");
        }
        break;
      case BetSize::Kind::kAllIn:
        if (!e.max) c.info(p, "all-in plays as the pot-limit maximum (an all-in only where the stack allows it)");
        break;
      default:
        break;
    }
  }
}

// Pot-limit info rows of the all-in rules (plo.md §5.3; pl3.md §3): under pot-limit they add or force the all-in
// only where it is legal. `entry_add`: the size entries ("/tree/sizes/<street>/<i>") whose own add_allin: true
// turns the added all-in on (a per-street / per-seat override).
void pot_limit_allin_diags(Ctx& c, double add_spr, double force_spr, bool add_allin_on,
                           const std::optional<double>& thr_pct, const std::vector<std::string>& entry_add) {
  const char* kOnlyLegal = "under pot-limit the rule adds or forces the all-in only where the all-in is legal "
                           "(the stack is at most the pot-limit maximum)";
  if (add_spr > 0) c.info("/tree/add_allin_spr", kOnlyLegal);
  if (force_spr > 0) c.info("/tree/force_allin_spr", kOnlyLegal);
  if (add_allin_on) c.info("/tree/add_allin", kOnlyLegal);
  for (const std::string& ep : entry_add) c.info(ep + "/add_allin", kOnlyLegal);
  if (thr_pct && *thr_pct < 100) c.info("/tree/allin_threshold_pct_stack", kOnlyLegal);
}

}  // namespace

CheckResult check(const std::string& text) {
  CheckResult res;
  Ctx c{res.diagnostics, ""};
  json root;
  try {
    root = json::parse(text);
  } catch (const json::exception& e) {
    c.err("", std::string("not JSON: ") + e.what());
    return res;
  }
  if (!root.is_object()) {
    c.err("", "not a JSON object");
    return res;
  }
  // gs.spot/1 and gs.spotdoc/1 are gone (spot_v2.md, preflop_scope.md §9.1 #8): no converter, no back-compat.
  auto legacy = [&](const std::string& ptr) {
    res.legacy = true;
    c.err(ptr, kLegacySpotMessage);
    return res;
  };
  // A gs.spotdoc/2 holding the spot: pointers get the "/spot" prefix.
  const json* spotp = &root;
  if (const json* sch = member(root, "schema"); sch && sch->is_string() && *sch == "gs.spotdoc/1") {
    return legacy("/schema");
  } else if (sch && sch->is_string() && *sch == "gs.spotdoc/2") {
    spotp = member(root, "spot");
    if (!spotp || !spotp->is_object()) {
      c.err("/spot", "a gs.spotdoc/2 needs a \"spot\" object");
      return res;
    }
    // The envelope is the app's (only /spot enters the spot key and the engine): its problems are warnings
    // at their own pointers, so a document from a newer app still checks (spot_adapter.md §2).
    for (auto it = root.begin(); it != root.end(); ++it) {
      static const std::set<std::string> kTop = {"schema",  "name",      "spot", "engine",
                                                 "targets", "solutions", "ui"};
      if (!kTop.count(it.key()))
        c.warn("/" + pointer_token(it.key()), "unknown member \"" + it.key() + "\" (ignored)");
    }
    if (const json* en = member(root, "engine")) {
      if (!en->is_object()) {
        c.warn("/engine", "must be an object {engine_id, threads, perf, options} (ignored)");
      } else {
        for (auto it = en->begin(); it != en->end(); ++it)
          if (it.key() != "engine_id" && it.key() != "threads" && it.key() != "perf" && it.key() != "options")
            c.warn("/engine/" + pointer_token(it.key()), "unknown member \"" + it.key() + "\" (ignored)");
        const json* id = member(*en, "engine_id");
        const json* op = member(*en, "options");
        // The options of the engine the document names, else of the engine its spot solves on (PL4b: a PLO
        // variant's is hu_postflop_omaha).
        const json* sg = member(*spotp, "game");
        const json* sv = sg && sg->is_object() ? member(*sg, "variant") : nullptr;
        const bool plo_spot =
            sv && sv->is_string() && parse_variant(sv->get_ref<const std::string&>()) && *sv != "nlhe";
        const bool omaha = id ? id->is_string() && *id == kOmahaEngineId : plo_spot;
        const bool holdem = id ? id->is_string() && *id == kHuEngineId : !plo_spot;
        if (op && (omaha || holdem)) {
          try {
            if (omaha)
              parse_omaha_engine_json(op->dump());
            else
              parse_engine_json(op->dump());
          } catch (const std::invalid_argument& e) {
            c.warn("/engine/options", e.what());
          }
        }
      }
    }
    c.prefix = "/spot";
  }
  const json& s = *spotp;
  if (const json* sch = member(s, "schema"); sch && sch->is_string() && *sch == "gs.spot/1") {
    return legacy("/schema");
  } else if (!sch || !sch->is_string() || *sch != "gs.spot/2") {
    c.err("/schema", "expected \"gs.spot/2\"");
    return res;
  }
  // A preflop-rooted spot (spot_v2.md §2): the rule layer's diagnostics (MC3's parser and compiler, spot_v2.md
  // §8), then the engine error: such spots belong to the MCCFR engines, the HU postflop engine starts later.
  {
    const json* st = member(s, "start");
    const json* sv = st && st->is_object() ? member(*st, "street") : nullptr;
    const json* tr = member(s, "tree");
    const json* kd = tr && tr->is_object() ? member(*tr, "kind") : nullptr;
    const bool preflop_street = sv && sv->is_string() && *sv == "preflop";
    const bool rules_tree = kd && kd->is_string() && *kd == "rules";
    if (preflop_street || (rules_tree && !sv)) {
      res.preflop_rooted = true;
      const mccfr::rules::CompileResult cr = mccfr::rules::compile_json(text);
      // compile_json's pointers already carry the "/spot" prefix inside a document.
      for (const mccfr::rules::Diagnostic& d : cr.diagnostics) {
        res.diagnostics.push_back({d.severity, d.pointer, d.message, 0});
        if (d.severity >= 2) ++c.errors;
      }
      c.err("/start/street", "a preflop-rooted spot needs an MCCFR engine (nlhe_mccfr); the HU postflop engine "
                             "starts on the flop, turn or river");
      return res;
    }
    if (rules_tree) {
      c.err("/tree/kind", "a postflop-rooted spot needs tree.kind \"sizes\" (\"rules\" starts preflop)");
      return res;
    }
  }
  unknown_keys(c, s, "", {"schema", "game", "seats", "start", "tree"});

  // ---- game ----
  double bb = 1, chip_unit = 1, rake_pct = 0, sb = -1, ante_amount = 0;
  std::string ante_mode = "none";
  bool no_flop_no_drop = true;
  std::optional<double> rake_cap;
  std::optional<CapTiersIn> cap_tiers;  // UA5
  std::optional<double> tier_cap;      // the cap the tiers give this spot (rake_cap without tiers)
  BetLimit limit = BetLimit::kNoLimit;  // PL3: pot-limit hold'em solves on the HU engine too
  // PL4b: check_spot routes on the variant; each engine checks its own (plo.md §2.3).
  Variant variant = Variant::kNlhe;
  const json* game = member(s, "game");
  if (!game || !game->is_object()) {
    c.err("/game", "missing or not an object");
  } else {
    unknown_keys(c, *game, "/game", {"variant", "limit", "chip_unit", "bb", "sb", "ante", "rake"});
    const json* var = member(*game, "variant");
    const std::optional<Variant> pv =
        var && var->is_string() ? parse_variant(var->get_ref<const std::string&>()) : std::nullopt;
    if (!pv)
      c.err("/game/variant", "must be \"nlhe\", \"plo4\", \"plo5\" or \"plo6\"");
    else
      variant = *pv;
    limit = parse_game_limit(c, *game);
    if (!member(*game, "limit"))
      limit = variant_info(variant).default_limit;  // plo*: pot-limit (plo.md §2.1)
    if (!member(*game, "bb")) c.err("/game/bb", "missing");
    bb = number(c, *game, "bb", "/game/bb", 1, 0, true);
    chip_unit = number(c, *game, "chip_unit", "/game/chip_unit", 1, 0, true);
    if (member(*game, "sb")) {
      sb = number(c, *game, "sb", "/game/sb", -1, 0, false);
      if (sb > bb) c.err("/game/sb", "the small blind " + fmt(sb) + " is larger than the big blind " + fmt(bb));
    }
    if (const json* an = member(*game, "ante")) {
      if (!an->is_object()) {
        c.err("/game/ante", "must be an object {mode, amount}");
      } else {
        unknown_keys(c, *an, "/game/ante", {"mode", "amount"});
        const json* md = member(*an, "mode");
        if (!md || !md->is_string() || (*md != "none" && *md != "each" && *md != "bb"))
          c.err("/game/ante/mode", "must be \"none\", \"each\" or \"bb\"");
        else
          ante_mode = *md;
        ante_amount = number(c, *an, "amount", "/game/ante/amount", 0, 0, false);
        if (ante_mode != "none" && !(ante_amount > 0))
          c.warn("/game/ante/amount", "ante mode \"" + ante_mode + "\" with no amount: no ante is posted");
      }
    }
    if (const json* rake = member(*game, "rake")) {
      if (!rake->is_object()) {
        c.err("/game/rake", "must be an object {pct, cap, no_flop_no_drop}");
      } else {
        unknown_keys(c, *rake, "/game/rake", {"pct", "cap", "no_flop_no_drop", "cap_tiers"});
        rake_pct = number(c, *rake, "pct", "/game/rake/pct", 0, 0, false, 100);
        if (member(*rake, "cap")) rake_cap = number(c, *rake, "cap", "/game/rake/cap", 0, 0, false);
        if (const json* nf = member(*rake, "no_flop_no_drop")) {
          if (!nf->is_boolean())
            c.err("/game/rake/no_flop_no_drop", "must be true or false");
          else
            no_flop_no_drop = nf->get<bool>();
        }
        // UA5: tiers by players who saw the flop give a heads-up postflop spot one cap (2 saw it).
        const json* sj = member(s, "seats");
        const int nseats = sj && sj->is_array() ? int(sj->size()) : 0;
        cap_tiers = read_cap_tiers(c, *rake, "/game/rake/cap_tiers", nseats);
        bool tier_applied = false;
        if (cap_tiers)
          tier_cap = postflop_tier_cap(c, *cap_tiers, rake_cap, nseats > 0 ? nseats : 2, rake_pct,
                                       "/game/rake/cap_tiers", &tier_applied);
        if (rake_pct > 0 && rake_cap && *rake_cap == 0 && !tier_applied)
          c.warn("/game/rake/cap", "cap 0 means no rake (postflop-solver rule); use null for no cap");
      }
    }
  }
  // Default small blind: bb / 2 rounded down to the chip unit (spot_v2.md §4). Every amount is a multiple of
  // the chip unit, but the blinds and antes of a postflop-rooted spot are display only (the pot already holds
  // them), so a given small blind or ante off the chip unit is a warning, not an error.
  if (sb < 0)
    sb = std::floor(bb / 2 / chip_unit + 1e-9) * chip_unit;
  else if (chip_unit > 0 && !multiple_of(sb, chip_unit))
    c.warn("/game/sb", "the small blind " + fmt(sb) + " is not a multiple of the chip unit " + fmt(chip_unit));
  if (chip_unit > 0 && ante_mode != "none" && ante_amount > 0 && !multiple_of(ante_amount, chip_unit))
    c.warn("/game/ante/amount",
           "the ante " + fmt(ante_amount) + " is not a multiple of the chip unit " + fmt(chip_unit));

  // ---- seats (postflop action order: seat 0 acts first, OOP; seat 1 is IP) ----
  std::vector<SeatIn> seats;
  const json* seats_j = member(s, "seats");
  if (!seats_j || !seats_j->is_array()) {
    c.err("/seats", "missing or not an array");
  } else {
    for (size_t i = 0; i < seats_j->size(); ++i) {
      const json& p = (*seats_j)[i];
      const std::string ptr = "/seats/" + std::to_string(i);
      SeatIn seat;
      if (!p.is_object()) {
        c.err(ptr, "must be an object {id, stack, range, committed}");
        seats.push_back(seat);
        continue;
      }
      unknown_keys(c, p, ptr, {"id", "stack", "range", "range_weights", "committed"});
      const json* id = member(p, "id");
      if (!id || !id->is_string() || id->get_ref<const std::string&>().size() > 16 ||
          !valid_seat_id_chars(id->get_ref<const std::string&>()))
        c.err(ptr + "/id", "seat id must be 1-16 letters, digits, '_' or '+', starting with a letter");
      else
        seat.id = *id;
      if (!member(p, "stack")) c.err(ptr + "/stack", "missing");
      seat.stack = number(c, p, "stack", ptr + "/stack", 0, 0, true);
      if (const json* cm = member(p, "committed")) {
        if (!cm->is_number() || !(cm->get<double>() >= 0) || !std::isfinite(cm->get<double>()))
          c.err(ptr + "/committed", "must be a number >= 0");
        else
          seat.committed = cm->get<double>();
      }
      seats.push_back(seat);
    }
    if (seats.size() != 2)
      c.err("/seats", "the HU postflop engine needs exactly 2 seats (got " + std::to_string(seats.size()) + ")" +
                          (seats.size() == 3 ? "; three seats solve with nlhe_mccfr (abstracted)" : ""));
    res.multiway = seats.size() == 3;  // MC14: check_multiway() takes it (the facade routes on this flag)
    for (size_t i = 0; i < seats.size(); ++i)
      for (size_t k = 0; k < i; ++k)
        if (!seats[i].id.empty() && seats[i].id == seats[k].id)
          c.err("/seats/" + std::to_string(i) + "/id", "duplicate seat id \"" + seats[i].id + "\"");
  }
  const bool hu =
      seats.size() == 2 && !seats[0].id.empty() && !seats[1].id.empty() && seats[0].id != seats[1].id;
  auto seat_index = [&](const std::string& id) -> int {
    for (size_t i = 0; i < seats.size(); ++i)
      if (seats[i].id == id) return int(i);
    return -1;
  };

  // ---- start ----
  int street = -1;
  std::vector<Card> board;
  double pot = 0;
  const int oop = hu ? 0 : -1;  // seat 0 acts first postflop (spot_v2.md §3)
  const json* start = member(s, "start");
  if (!start || !start->is_object()) {
    c.err("/start", "missing or not an object");
  } else {
    unknown_keys(c, *start, "/start", {"street", "board", "pot"});
    const json* st = member(*start, "street");
    if (!st || !st->is_string()) {
      c.err("/start/street", "missing");
    } else if ((street = street_of(*st)) < 0) {
      c.err("/start/street", "must be \"preflop\", \"flop\", \"turn\" or \"river\"");
    }
    const json* bd = member(*start, "board");
    if (!bd || !bd->is_string()) {
      c.err("/start/board", "missing");
    } else {
      const std::string& b = bd->get_ref<const std::string&>();
      bool ok = b.size() % 2 == 0 && b.size() <= 10;
      for (size_t i = 0; ok && i < b.size(); i += 2) {
        ok = std::string("23456789TJQKA").find(b[i]) != std::string::npos &&
             std::string("cdhs").find(b[i + 1]) != std::string::npos;
        if (ok) board.push_back(*parse_card(b.substr(i, 2)));
      }
      if (!ok) {
        c.err("/start/board", "malformed board \"" + b + "\" (cards like Qs, Th, 2c)");
        board.clear();
      } else {
        std::set<Card> u(board.begin(), board.end());
        if (u.size() != board.size()) {
          c.err("/start/board", "duplicate card on the board");
          board.clear();
        } else if (street >= 0 && int(board.size()) != 3 + street) {
          c.err("/start/board", "a " + std::string(kStreetNames[street]) + " spot needs " +
                                    std::to_string(3 + street) + " board cards, got " +
                                    std::to_string(board.size()));
          board.clear();
        }
      }
    }
    if (!member(*start, "pot")) c.err("/start/pot", "missing");
    pot = number(c, *start, "pot", "/start/pot", 0, 0, true);
  }
  // seats[].committed: chips each seat put into the pot before the spot (display; dead money = pot - sum).
  bool any_committed = false;
  if (hu) {
    double sum = 0;
    std::string last;
    for (int i = 0; i < 2; ++i)
      if (seats[i].committed) {
        any_committed = true;
        sum += *seats[i].committed;
        last = "/seats/" + std::to_string(i) + "/committed";
      }
    if (!last.empty() && pot > 0 && sum > pot * (1 + 1e-12))
      c.warn(last, "committed amounts sum to " + fmt(sum) + ", more than the pot " + fmt(pot));
    else if (!last.empty() && pot > 0 && sum < pot * (1 - 1e-12))
      c.info(last, "dead money " + fmt(pot - sum) + " (pot " + fmt(pot) + " - committed " + fmt(sum) + ")");
  }
  // Committed amount of a seat in the normalized form: equal shares of the pot when no seat gives one.
  auto committed_of = [&](int i) -> double {
    return !any_committed ? pot / 2 : seats[size_t(i)].committed.value_or(0.0);
  };
  // Chip units and engine limits.
  double eff = 0;
  if (hu && seats[0].stack > 0 && seats[1].stack > 0) {
    eff = std::min(seats[0].stack, seats[1].stack);
    if (seats[0].stack != seats[1].stack) {
      const int big = seats[0].stack > seats[1].stack ? 0 : 1;
      c.warn("/seats/" + std::to_string(big) + "/stack",
             "stacks differ: the HU engine plays the effective stack " + fmt(eff));
    }
    for (int i = 0; i < 2; ++i)
      if (!multiple_of(seats[i].stack, chip_unit))
        c.err("/game/chip_unit",
              "stack " + fmt(seats[i].stack) + " is not a multiple of the chip unit " + fmt(chip_unit));
  }
  if (pot > 0 && !multiple_of(pot, chip_unit))
    c.err("/game/chip_unit", "pot " + fmt(pot) + " is not a multiple of the chip unit " + fmt(chip_unit));
  if (pot > 0 && eff > 0 && (pot + 2 * eff) / chip_unit > double(1 << 30))
    c.err("/start/pot", "pot + stacks exceed the engine's limit of 2^30 chip units");

  // ---- ranges (seats[].range) ----
  std::array<Range, 2> ranges;  // by seat index
  std::array<std::string, 2> plo_ranges;  // PL4b: a PLO variant's ranges, normalized PloRangeExpr text
  std::array<std::optional<HuSpot::RangeWeights>, 2> plo_range_weights;  // PL6x: iso_f32_b64 weights
  std::array<bool, 2> range_ok{false, false};
  auto decode_b64 = [](const std::string& b64) -> std::optional<std::vector<uint8_t>> {
    auto dec = [](char ch) -> int {
      if (ch >= 'A' && ch <= 'Z') return ch - 'A';
      if (ch >= 'a' && ch <= 'z') return 26 + (ch - 'a');
      if (ch >= '0' && ch <= '9') return 52 + (ch - '0');
      if (ch == '+') return 62;
      if (ch == '/') return 63;
      return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(b64.size() * 3 / 4);
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : b64) {
      if (std::isspace(static_cast<unsigned char>(ch))) continue;
      if (ch == '=') break;
      const int v = dec(ch);
      if (v < 0) return std::nullopt;
      buf = (buf << 6) | uint32_t(v);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        out.push_back(uint8_t((buf >> bits) & 0xFFu));
      }
    }
    return out;
  };
  if (hu) {
    for (int i = 0; i < 2; ++i) {
      const std::string ptr = "/seats/" + std::to_string(i) + "/range";
      const std::string wptr = "/seats/" + std::to_string(i) + "/range_weights";
      const json* r = member((*seats_j)[size_t(i)], "range");
      const json* rw = member((*seats_j)[size_t(i)], "range_weights");
      if (r && rw) {
        c.err(wptr, "cannot set both range and range_weights");
        continue;
      }
      if (rw) {
        if (variant != Variant::kPlo4) {
          c.err(wptr, "range_weights is only supported for PLO4");
          continue;
        }
        if (!rw->is_object()) {
          c.err(wptr, "must be an object {encoding, data}");
          continue;
        }
        const json* enc = member(*rw, "encoding");
        const json* dat = member(*rw, "data");
        if (!enc || !enc->is_string() || enc->get_ref<const std::string&>() != "iso_f32_b64") {
          c.err(wptr + "/encoding", "unsupported range_weights encoding (expected \"iso_f32_b64\")");
          continue;
        }
        if (!dat || !dat->is_string()) {
          c.err(wptr + "/data", "missing base64 data");
          continue;
        }
        constexpr size_t kPlo4Classes = 16432;
        const auto raw = decode_b64(dat->get_ref<const std::string&>());
        if (!raw || raw->size() != kPlo4Classes * sizeof(float)) {
          c.err(wptr + "/data", "iso_f32_b64 data must decode to 16,432 little-endian float32 values (65,728 bytes)");
          continue;
        }
        std::vector<float> ws(kPlo4Classes);
        std::memcpy(ws.data(), raw->data(), raw->size());
        bool bad = false, any_pos = false;
        for (float w : ws) {
          if (!std::isfinite(w) || w < 0.0f || w > 1.0f) {
            bad = true;
            break;
          }
          if (w > 0.0f) any_pos = true;
        }
        if (bad) {
          c.err(wptr + "/data", "range_weights values must be finite numbers in [0, 1]");
          continue;
        }
        if (!any_pos) {
          c.err(wptr + "/data", "range_weights has no hands with positive weight");
          continue;
        }
        plo_range_weights[size_t(i)] = HuSpot::RangeWeights{"iso_f32_b64", dat->get<std::string>(), std::move(ws)};
        range_ok[i] = true;
        continue;
      }
      if (!r || !r->is_string()) {
        c.err(ptr, "missing range for seat " + seats[i].id);
        continue;
      }
      if (variant != Variant::kNlhe) {
        // The PLO grammar (PL2, plo.md §4). Not evaluated here (a PLO6 range takes seconds): the engine's
        // build and estimate report a range with no hand left on the board (pl4.md §11.3).
        try {
          const PloRangeExpr e = PloRangeExpr::parse(r->get_ref<const std::string&>(), hole_cards(variant));
          for (const PloRangeDiagnostic& w : e.parse_warnings())
            c.warn(ptr, w.message + " (at character " + std::to_string(w.offset + 1) + ")");
          plo_ranges[size_t(i)] = e.normalized();
          range_ok[i] = true;
        } catch (const PloRangeError& e) {
          c.err(ptr, std::string(e.what()) + " (at character " + std::to_string(e.offset() + 1) + ")");
        }
        continue;
      }
      try {
        ranges[i] = Range::parse(r->get_ref<const std::string&>());
      } catch (const RangeParseError& e) {
        c.err(ptr, e.what());
        continue;
      }
      if (ranges[i].empty()) {
        c.err(ptr, "empty range");
        continue;
      }
      if (!board.empty() && private_hands(ranges[i], mask_of(board)).hands.empty()) {
        // diagnostics.md lists this as a warning; it is an error because no solver can be built.
        c.err(ptr, "every combo of the range conflicts with the board");
        continue;
      }
      range_ok[i] = true;
    }
  }

  // ---- tree ----
  bool pio = true;
  std::array<std::array<SeatSizesIn, 2>, 3> sz;  // [street][seat index]
  std::array<DonkIn, 3> donk;
  double add_spr = 0, force_spr = 0, merging = 0;
  std::optional<double> thr_pct, add_max_pct, min_bet;
  bool add_allin_on = false, dont3 = false, cap_nl = true;
  std::optional<std::array<int, 3>> raise_cap;
  std::string force_flop = "none";
  std::optional<std::pair<std::vector<SizeExpr>, std::vector<SizeExpr>>> after_raise;
  std::vector<EditIn> edits_in;
  const json* tree = member(s, "tree");
  auto sizes_of = [&](const json& o, const char* key, const std::string& ptr,
                      bool raise) -> std::vector<SizeExpr> {
    const json* v = member(o, key);
    if (!v) return {};
    if (!v->is_string()) {
      c.err(ptr, "must be a string of comma-separated sizes");
      return {};
    }
    SizeList l = parse_size_list(v->get_ref<const std::string&>(), raise, pio);
    if (!l.ok()) c.err(ptr, l.error);
    return l.items;
  };
  if (!tree || !tree->is_object()) {
    c.err("/tree", "missing or not an object");
  } else {
    const json* kind = member(*tree, "kind");
    if (!kind || !kind->is_string()) {
      c.err("/tree/kind", "missing");
    } else if (*kind == "rules") {
      c.err("/tree/kind", "rule-based trees (\"rules\") are not implemented by the HU engine");
    } else if (*kind != "sizes") {
      c.err("/tree/kind", "must be \"sizes\" or \"rules\"");
    } else {
      const json& t = *tree;
      unknown_keys(c, t, "/tree",
                   {"kind", "syntax", "sizes", "add_allin_spr", "force_allin_spr", "merging",
                    "allin_threshold_pct_stack", "add_allin", "raise_cap", "cap_mode", "dont_3bet",
                    "force_flop", "min_bet", "one_size_after_raise", "edits"});
      if (const json* sy = member(t, "syntax")) {
        if (!sy->is_string() || (*sy != "pio" && *sy != "engine"))
          c.err("/tree/syntax", "must be \"pio\" or \"engine\"");
        else
          pio = *sy == "pio";
      }
      const json* sizes = member(t, "sizes");
      if (!sizes || !sizes->is_object()) {
        c.err("/tree/sizes", "missing or not an object");
      } else {
        unknown_keys(c, *sizes, "/tree/sizes", {"flop", "turn", "river", "donk"});
        for (int st = 0; st < 3; ++st) {
          const std::string sp = std::string("/tree/sizes/") + kStreetNames[st];
          const json* arr = member(*sizes, kStreetNames[st]);
          if (!arr) continue;
          if (!arr->is_array()) {
            c.err(sp, "must be an array of {seat, bet, raise}");
            continue;
          }
          std::set<std::string> seen;
          for (size_t i = 0; i < arr->size(); ++i) {
            const json& e = (*arr)[i];
            const std::string ep = sp + "/" + std::to_string(i);
            if (!e.is_object()) {
              c.err(ep, "must be an object {seat, bet, raise}");
              continue;
            }
            unknown_keys(c, e, ep, {"seat", "role", "bet", "raise", "add_allin", "dont_3bet"});
            // An entry names its seat by id or by postflop role (OOP = seat 0, IP = seat 1; spot_v2.md §6).
            const json* seat = member(e, "seat");
            const json* role = member(e, "role");
            int si = -1;
            if (seat && role) {
              c.err(ep, "give \"seat\" or \"role\", not both");
            } else if (role) {
              if (!role->is_string() || (*role != "OOP" && *role != "IP"))
                c.err(ep + "/role", "must be \"OOP\" or \"IP\"");
              else
                si = *role == "OOP" ? 0 : 1;
            } else {
              si = seat && seat->is_string() ? seat_index(*seat) : -1;
              if (si < 0) c.err(ep + "/seat", "unknown seat id");
            }
            if (si >= 0 && hu && !seen.insert(seats[size_t(si)].id).second) {
              c.err(ep + (role ? "/role" : "/seat"), "seat listed twice on the " + std::string(kStreetNames[st]));
              si = -1;
            }
            SeatSizesIn in;
            in.index = int(i);
            in.bet = sizes_of(e, "bet", ep + "/bet", false);
            in.raise = sizes_of(e, "raise", ep + "/raise", true);
            for (const char* f : {"add_allin", "dont_3bet"}) {
              if (const json* b = member(e, f)) {
                if (!b->is_boolean())
                  c.err(ep + "/" + f, "must be true or false");
                else
                  (std::string(f) == "add_allin" ? in.add_allin : in.dont_3bet) = b->get<bool>();
              }
            }
            if (si >= 0 && si < 2) {
              if (in.dont_3bet && si == oop)
                c.warn(ep + "/dont_3bet", "ignored: \"don't 3-bet\" applies to the IP player");
              sz[st][si] = in;
            }
          }
          if (street >= 0 && st < street && !arr->empty())
            c.warn(sp, "ignored: the spot starts on the " + std::string(kStreetNames[street]));
        }
        if (const json* dk = member(*sizes, "donk")) {
          if (!dk->is_object()) {
            c.err("/tree/sizes/donk", "must be an object {turn, river}");
          } else {
            unknown_keys(c, *dk, "/tree/sizes/donk", {"turn", "river"});
            for (int st = 1; st < 3; ++st) {
              const std::string dp = std::string("/tree/sizes/donk/") + kStreetNames[st];
              const json* v = member(*dk, kStreetNames[st]);
              if (!v) continue;
              if (!v->is_string()) {
                c.err(dp, "must be a string");
                continue;
              }
              const std::string tl = trim_lower(*v);
              if (tl.empty()) continue;  // OOP's regular bet sizes
              donk[st].given = true;
              if (tl == "none") {
                donk[st].none = true;
              } else {
                SizeList l = parse_size_list(v->get_ref<const std::string&>(), false, pio);
                if (!l.ok()) c.err(dp, l.error);
                donk[st].sizes = l.items;
              }
              if (street >= 0 && st <= street)
                c.warn(dp, "ignored: donk bets need a previous street in the tree");
            }
          }
        }
      }
      add_spr = number(c, t, "add_allin_spr", "/tree/add_allin_spr", 0, 0, false);
      force_spr = number(c, t, "force_allin_spr", "/tree/force_allin_spr", 0, 0, false);
      merging = number(c, t, "merging", "/tree/merging", 0, 0, false);
      if (member(t, "allin_threshold_pct_stack"))
        thr_pct =
            number(c, t, "allin_threshold_pct_stack", "/tree/allin_threshold_pct_stack", 100, 0, false, 100);
      if (const json* aa = member(t, "add_allin")) {
        if (!aa->is_object()) {
          c.err("/tree/add_allin", "must be null or an object {max_pot_pct}");
        } else {
          unknown_keys(c, *aa, "/tree/add_allin", {"max_pot_pct"});
          add_allin_on = true;
          if (member(*aa, "max_pot_pct"))
            add_max_pct = number(c, *aa, "max_pot_pct", "/tree/add_allin/max_pot_pct", 0, 0, false);
        }
      }
      if (const json* rc = member(t, "raise_cap")) {
        if (!rc->is_array() || rc->size() != 3) {
          c.err("/tree/raise_cap", "must be null or three entries [flop, turn, river]");
        } else {
          std::array<int, 3> caps{-1, -1, -1};
          bool ok = true;
          for (int i = 0; i < 3; ++i) {
            const json& x = (*rc)[i];
            if (x.is_null()) continue;
            if (!x.is_number_integer() || x.get<int64_t>() < 0 || x.get<int64_t>() > 1000)
              ok = false;
            else
              caps[i] = int(x.get<int64_t>());
          }
          if (!ok)
            c.err("/tree/raise_cap", "entries must be null or integers >= 0");
          else if (caps != std::array<int, 3>{-1, -1, -1})
            raise_cap = caps;
        }
      }
      cap_nl = parse_cap_mode(c, t, limit, cap_nl);
      if (const json* d3 = member(t, "dont_3bet")) {
        if (!d3->is_boolean())
          c.err("/tree/dont_3bet", "must be true or false");
        else
          dont3 = d3->get<bool>();
      }
      if (const json* ff = member(t, "force_flop")) {
        if (!ff->is_string() || (*ff != "none" && *ff != "oop_bet" && *ff != "oop_check_ip_bet"))
          c.err("/tree/force_flop", "must be \"none\", \"oop_bet\" or \"oop_check_ip_bet\"");
        else
          force_flop = *ff;
        if (force_flop != "none" && street > 0)
          c.warn("/tree/force_flop", "ignored: the spot does not start on the flop");
      }
      if (member(t, "min_bet")) {
        min_bet = number(c, t, "min_bet", "/tree/min_bet", 0, 0, false);
        if (eff > 0 && *min_bet > eff)
          c.err("/tree/min_bet", "above the effective stack " + fmt(eff));
        else if (!multiple_of(*min_bet, chip_unit))
          c.err("/tree/min_bet", "not a multiple of the chip unit");
        if (*min_bet == 0) min_bet.reset();
      }
      if (const json* os = member(t, "one_size_after_raise")) {
        if (!os->is_object()) {
          c.err("/tree/one_size_after_raise", "must be null or an object {bet, raise}");
        } else {
          unknown_keys(c, *os, "/tree/one_size_after_raise", {"bet", "raise"});
          after_raise.emplace(sizes_of(*os, "bet", "/tree/one_size_after_raise/bet", false),
                              sizes_of(*os, "raise", "/tree/one_size_after_raise/raise", true));
        }
      }
      if (const json* ed = member(t, "edits")) {
        if (!ed->is_array()) {
          c.err("/tree/edits", "must be an array");
        } else {
          for (size_t i = 0; i < ed->size(); ++i) {
            const json& e = (*ed)[i];
            const std::string ep = "/tree/edits/" + std::to_string(i);
            if (!e.is_object()) {
              c.err(ep, "must be an object");
              continue;
            }
            const json* op = member(e, "op");
            if (!op || !op->is_string()) {
              c.err(ep + "/op", "missing or not a string");
              continue;
            }
            const std::string& ops = op->get_ref<const std::string&>();
            EditIn ein;
            if (ops == "add_size")
              ein.op = TreeEdit::Op::kAddSize;
            else if (ops == "remove_action")
              ein.op = TreeEdit::Op::kRemoveAction;
            else if (ops == "replace_sizes")
              ein.op = TreeEdit::Op::kReplaceSizes;
            else if (ops == "raise_cap")
              ein.op = TreeEdit::Op::kRaiseCap;
            else {
              c.err(ep + "/op",
                    "unknown edit op \"" + ops + "\" (expected add_size, remove_action, replace_sizes or raise_cap)");
              continue;
            }
            if (const json* atv = member(e, "at"); !atv || !atv->is_string()) {
              c.err(ep + "/at", "missing or not a template path string");
            } else {
              const std::string why = parse_template_path(atv->get_ref<const std::string&>(), hu, oop, seat_index,
                                                          ein.engine_at, ein.canonical_at);
              if (!why.empty()) c.err(ep + "/at", why);
            }
            if (const json* nt = member(e, "note")) {
              if (!nt->is_string()) {
                c.err(ep + "/note", "must be a string");
              } else {
                const std::string& raw = nt->get_ref<const std::string&>();
                size_t a = 0, b = raw.size();
                while (a < b && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
                while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
                if (b > a) ein.note = raw.substr(a, b - a);
              }
            }
            switch (ein.op) {
              case TreeEdit::Op::kAddSize: {
                unknown_keys(c, e, ep, {"op", "at", "size", "note"});
                const json* sv = member(e, "size");
                if (!sv || !sv->is_string() || sv->get_ref<const std::string&>().empty()) {
                  c.err(ep + "/size", "missing or empty size expression");
                } else {
                  const SizeList l = parse_size_list(sv->get_ref<const std::string&>(), /*for_raise=*/true, pio);
                  if (!l.ok())
                    c.err(ep + "/size", l.error);
                  else if (l.items.size() != 1)
                    c.err(ep + "/size", "add_size expects exactly one size expression");
                  else
                    ein.size = l.items;
                }
                break;
              }
              case TreeEdit::Op::kRemoveAction: {
                unknown_keys(c, e, ep, {"op", "at", "action", "note"});
                const json* av = member(e, "action");
                if (!av || !av->is_string() || !is_removable_action_token(av->get_ref<const std::string&>())) {
                  c.err(ep + "/action", "must be a bet, raise or all-in token (e.g. B18, R54, A975)");
                } else {
                  ein.action = av->get<std::string>();
                }
                break;
              }
              case TreeEdit::Op::kReplaceSizes: {
                unknown_keys(c, e, ep, {"op", "at", "bet", "raise", "seat", "streets", "scope", "note"});
                ein.has_bet = member(e, "bet") != nullptr;
                ein.has_raise = member(e, "raise") != nullptr;
                if (!ein.has_bet && !ein.has_raise)
                  c.err(ep, "replace_sizes must specify \"bet\" and/or \"raise\"");
                if (ein.has_bet) ein.bet = sizes_of(e, "bet", ep + "/bet", false);
                if (ein.has_raise) ein.raise = sizes_of(e, "raise", ep + "/raise", true);
                if (const json* sv = member(e, "seat")) {
                  if (!sv->is_string()) {
                    c.err(ep + "/seat", "must be a seat id string");
                  } else if (hu) {
                    const int si = seat_index(sv->get_ref<const std::string&>());
                    if (si < 0)
                      c.err(ep + "/seat", "unknown seat id \"" + sv->get<std::string>() + "\"");
                    else {
                      ein.seat_id = sv->get<std::string>();
                      ein.seat_idx = si;
                    }
                  }
                }
                if (const json* stv = member(e, "streets")) {
                  if (!stv->is_array() || stv->empty()) {
                    c.err(ep + "/streets", "must be a non-empty array of street names (flop, turn, river)");
                  } else {
                    ein.streets = {false, false, false};
                    bool ok = true;
                    for (const json& item : *stv) {
                      const int si = item.is_string() ? street_of(item.get_ref<const std::string&>()) : -1;
                      if (si < 0) {
                        c.err(ep + "/streets", "entries must be \"flop\", \"turn\" or \"river\"");
                        ok = false;
                        break;
                      }
                      if (ein.streets[si]) {
                        c.err(ep + "/streets", "duplicate street \"" + item.get<std::string>() + "\"");
                        ok = false;
                        break;
                      }
                      ein.streets[si] = true;
                    }
                    if (!ok) ein.streets = {true, true, true};
                  }
                }
                if (const json* sc = member(e, "scope")) {
                  if (!sc->is_string() || (*sc != "node" && *sc != "subtree"))
                    c.err(ep + "/scope", "must be \"node\" or \"subtree\"");
                  else
                    ein.scope = *sc == "node" ? TreeEdit::Scope::kNode : TreeEdit::Scope::kSubtree;
                }
                break;
              }
              case TreeEdit::Op::kRaiseCap: {
                unknown_keys(c, e, ep, {"op", "at", "cap", "note"});
                const json* cv = member(e, "cap");
                const bool bad_cap = !cv || !cv->is_number_integer() ||
                                     (cv->is_number_unsigned() ? cv->get<uint64_t>() > 1000
                                                               : (cv->get<int64_t>() < 0 || cv->get<int64_t>() > 1000));
                if (bad_cap)
                  c.err(ep + "/cap", "must be an integer in [0, 1000]");
                else
                  ein.cap = int(cv->get<int64_t>());
                break;
              }
            }
            edits_in.push_back(std::move(ein));
          }
        }
      }
    }
  }
  // Pot-limit diagnostics (PL3; plo.md §5.3): sizes the pot limit clamps, all-in rules that fire only where the
  // all-in is legal.
  if (limit == BetLimit::kPotLimit && street >= 0 && tree && tree->is_object()) {
    int edit_caps = 0;  // a raise_cap edit sets its street's cap to the node's raises + its cap
    for (const EditIn& ein : edits_in)
      if (ein.op == TreeEdit::Op::kRaiseCap) edit_caps += ein.cap;
    const GeoBound g = geo_bound(pot, eff, raise_cap, edit_caps, cap_nl);
    std::vector<std::string> entry_add;
    for (int st = street; st < 3; ++st)
      for (int i = 0; i < 2; ++i) {
        const SeatSizesIn& in = sz[st][i];
        if (in.index < 0) continue;
        const std::string ep = std::string("/tree/sizes/") + kStreetNames[st] + "/" + std::to_string(in.index);
        pot_limit_size_diags(c, ep + "/bet", in.bet, false, g, st, st);
        pot_limit_size_diags(c, ep + "/raise", in.raise, true, g, st, st);
        if (in.add_allin.value_or(false) && !add_allin_on) entry_add.push_back(ep);
      }
    for (int st = street + 1; st < 3; ++st)
      if (donk[st].given && !donk[st].none)
        pot_limit_size_diags(c, std::string("/tree/sizes/donk/") + kStreetNames[st], donk[st].sizes, false, g, st,
                             st);
    // The after-raise lists apply from the street of the raise to the river (st.raised stays set).
    if (after_raise) {
      pot_limit_size_diags(c, "/tree/one_size_after_raise/bet", after_raise->first, false, g, street, 2);
      pot_limit_size_diags(c, "/tree/one_size_after_raise/raise", after_raise->second, true, g, street, 2);
    }
    const GeoBound none{};  // edit sizes: their node's pot is not known here, no geometric bound
    for (size_t i = 0; i < edits_in.size(); ++i) {
      const std::string ep = "/tree/edits/" + std::to_string(i);
      pot_limit_size_diags(c, ep + "/size", edits_in[i].size, true, none, street, street);
      pot_limit_size_diags(c, ep + "/bet", edits_in[i].bet, false, none, street, street);
      pot_limit_size_diags(c, ep + "/raise", edits_in[i].raise, true, none, street, street);
    }
    pot_limit_allin_diags(c, add_spr, force_spr, add_allin_on, thr_pct, entry_add);
  }
  if (c.errors > 0 || !hu || street < 0 || oop < 0 || !range_ok[0] || !range_ok[1]) {
    if (c.errors == 0) c.err("", "incomplete spot");
    return res;
  }

  // ---- compile ----
  const int ip = 1 - oop;
  const std::array<int, 2> seat_of{oop, ip};  // engine player -> seat index
  HuSpot hs;
  hs.seat = seat_of;
  hs.seat_id = {seats[oop].id, seats[ip].id};
  // Flop cards sorted (rank, then suit, descending); later cards keep their order.
  std::sort(board.begin(), board.begin() + 3, [](Card a, Card b) { return a > b; });
  hs.board = board;
  hs.variant = variant;
  if (variant == Variant::kNlhe) {
    hs.ranges = {ranges[oop], ranges[ip]};
    for (int p = 0; p < 2; ++p) hs.hands[p] = private_hands(hs.ranges[p], mask_of(board));
  } else {
    hs.plo_ranges = {plo_ranges[size_t(oop)], plo_ranges[size_t(ip)]};
    hs.plo_range_weights = {plo_range_weights[size_t(oop)], plo_range_weights[size_t(ip)]};
  }
  hs.chip_unit = chip_unit;
  hs.bb = bb;
  hs.pot = pot;
  hs.effective_stack = eff;
  hs.rake_pct = rake_pct;
  for (int p = 0; p < 2; ++p) hs.start_committed[p] = committed_of(seat_of[p]);
  hs.rake_cap = cap_tiers ? tier_cap : rake_cap;  // UA5: the cap the tiers give two players who saw the flop

  // Effective Pio flags per street (streets before the start are dropped).
  std::array<std::array<bool, 2>, 3> eff_add{};  // [street][engine player]
  std::array<bool, 3> eff_d3{};
  for (int st = street; st < 3; ++st) {
    for (int p = 0; p < 2; ++p) eff_add[st][p] = sz[st][seat_of[p]].add_allin.value_or(add_allin_on);
    eff_d3[st] = sz[st][ip].dont_3bet.value_or(dont3);
  }

  TreeConfig& tc = hs.tree;
  try {
    tc.initial_street = Street(street);
    tc.starting_pot = int32_t(std::llround(pot / chip_unit));
    tc.effective_stack = int32_t(std::llround(eff / chip_unit));
    tc.limit = limit;
    // Rake (E15, docs/design/rake.md): gs.spot/2 pct -> rate, cap in display chips -> engine chips, null = none.
    tc.rake_rate = rake_pct / 100;
    tc.rake_cap = hs.rake_cap ? *hs.rake_cap / chip_unit : std::numeric_limits<double>::infinity();
    for (int st = street; st < 3; ++st) {
      for (int p = 0; p < 2; ++p) {
        const SeatSizesIn& in = sz[st][seat_of[p]];
        // Chip amounts are checked against the chip unit here; report them at the field (diagnostics.md).
        const std::string ep =
            std::string("/tree/sizes/") + kStreetNames[st] + "/" + std::to_string(in.index);
        try {
          tc.sizes[st][p].bet = to_bet_sizes(in.bet, chip_unit);
        } catch (const std::invalid_argument& e) {
          c.err(ep + "/bet", e.what());
        }
        try {
          tc.sizes[st][p].raise = to_bet_sizes(in.raise, chip_unit);
        } catch (const std::invalid_argument& e) {
          c.err(ep + "/raise", e.what());
        }
      }
      if (st > street && donk[st].given) {
        try {
          tc.donk_sizes[st] =
              donk[st].none ? std::vector<BetSize>{} : to_bet_sizes(donk[st].sizes, chip_unit);
        } catch (const std::invalid_argument& e) {
          c.err(std::string("/tree/sizes/donk/") + kStreetNames[st], e.what());
        }
      }
    }
    tc.add_allin_threshold = add_spr;
    tc.force_allin_threshold = force_spr;
    tc.merging_threshold = merging;
    if (raise_cap) tc.max_raises = *raise_cap;
    PioTreeOptions& po = tc.pio;
    if (thr_pct) po.allin_threshold = *thr_pct / 100.0;
    po.add_allin = eff_add;
    if (add_max_pct) po.add_allin_max_pot = *add_max_pct / 100.0;
    po.cap_allin = raise_cap.has_value() && cap_nl;
    po.dont_3bet = eff_d3;
    po.force_flop = street != 0                        ? PioTreeOptions::ForceFlop::kNone
                    : force_flop == "oop_bet"          ? PioTreeOptions::ForceFlop::kOopBet
                    : force_flop == "oop_check_ip_bet" ? PioTreeOptions::ForceFlop::kOopCheckIpBet
                                                       : PioTreeOptions::ForceFlop::kNone;
    if (min_bet) po.min_bet = int32_t(std::llround(*min_bet / chip_unit));
    if (after_raise) {
      BetSizeOptions o;
      try {
        o.bet = to_bet_sizes(after_raise->first, chip_unit);
      } catch (const std::invalid_argument& e) {
        c.err("/tree/one_size_after_raise/bet", e.what());
      }
      try {
        o.raise = to_bet_sizes(after_raise->second, chip_unit);
      } catch (const std::invalid_argument& e) {
        c.err("/tree/one_size_after_raise/raise", e.what());
      }
      po.after_raise = std::move(o);
    }
    bool has_raise_cap_edit = false;
    for (size_t i = 0; i < edits_in.size(); ++i) {
      const EditIn& ein = edits_in[i];
      const std::string ep = "/tree/edits/" + std::to_string(i);
      TreeEdit te;
      te.op = ein.op;
      te.at = ein.engine_at;
      switch (ein.op) {
        case TreeEdit::Op::kAddSize:
          try {
            auto bs = to_bet_sizes(ein.size, chip_unit);
            if (!bs.empty()) te.size = bs[0];
          } catch (const std::invalid_argument& e) {
            c.err(ep + "/size", e.what());
          }
          break;
        case TreeEdit::Op::kRemoveAction:
          te.action = ein.action;
          break;
        case TreeEdit::Op::kReplaceSizes:
          te.player = ein.seat_idx < 0 ? -1 : (ein.seat_idx == oop ? 0 : 1);
          te.streets = ein.streets;
          te.scope = ein.scope;
          if (ein.has_bet) {
            try {
              te.bet = to_bet_sizes(ein.bet, chip_unit);
            } catch (const std::invalid_argument& e) {
              c.err(ep + "/bet", e.what());
            }
          }
          if (ein.has_raise) {
            try {
              te.raise = to_bet_sizes(ein.raise, chip_unit);
            } catch (const std::invalid_argument& e) {
              c.err(ep + "/raise", e.what());
            }
          }
          break;
        case TreeEdit::Op::kRaiseCap:
          te.cap = ein.cap;
          has_raise_cap_edit = true;
          break;
      }
      tc.edits.push_back(std::move(te));
    }
    po.cap_allin = (raise_cap.has_value() || has_raise_cap_edit) && cap_nl;
    if (c.errors == 0) {
      // Validates and runs the builder's checks (kMaxActions, forced actions, edits) without storing the full
      // solver, and gives up past kMaxTemplateNodes so that a pathological size grid costs milliseconds.
      const TreeCount cnt = count_tree_nodes(tc, kMaxTemplateNodes);
      if (cnt.exceeded) {
        res.tree_too_large = true;
        c.err("/tree", "tree too large: more than " + std::to_string(kMaxTemplateNodes) +
                           " betting nodes (use fewer sizes, a raise cap or larger merging)");
      } else {
        res.template_nodes = cnt.nodes;
      }
    }
  } catch (const TreeEditError& e) {
    c.err("/tree/edits/" + std::to_string(e.index) + edit_field_suffix(e.field), e.what());
  } catch (const std::invalid_argument& e) {
    c.err("/tree", e.what());
  }
  if (c.errors > 0) return res;

  // ---- normalized form (schemas/README.md §4) ----
  json n;
  n["schema"] = "gs.spot/2";
  n["game"] = {
      {"variant", std::string(variant_name(variant))}, {"bb", bb}, {"sb", sb}, {"chip_unit", chip_unit}};
  // game.limit is written for every spot except hold'em no-limit, whose keys stay as before (plo.md §2.1, PL0).
  if (variant != Variant::kNlhe || limit != BetLimit::kNoLimit) n["game"]["limit"] = limit_name(limit);
  n["game"]["ante"] = {{"mode", ante_mode}};
  if (ante_mode != "none") n["game"]["ante"]["amount"] = ante_amount;
  n["game"]["rake"] = {{"pct", rake_pct}, {"no_flop_no_drop", no_flop_no_drop}};
  if (rake_cap) n["game"]["rake"]["cap"] = *rake_cap;
  if (cap_tiers) n["game"]["rake"]["cap_tiers"] = cap_tiers->to_json();  // UA5: keys change only with tiers
  n["seats"] = json::array();
  for (int i = 0; i < 2; ++i) {
    json se = {{"id", seats[i].id}, {"stack", seats[i].stack}, {"committed", committed_of(i)}};
    if (variant != Variant::kNlhe && plo_range_weights[size_t(i)]) {
      se["range_weights"] = {{"encoding", plo_range_weights[size_t(i)]->encoding},
                             {"data", plo_range_weights[size_t(i)]->data}};
    } else {
      se["range"] = variant == Variant::kNlhe ? ranges[i].to_string() : plo_ranges[size_t(i)];
    }
    n["seats"].push_back(std::move(se));
  }
  std::string bstr;
  for (Card cd : board) bstr += card_string(cd);
  n["start"] = {{"street", kStreetNames[street]}, {"board", bstr}, {"pot", pot}};
  json t;
  t["kind"] = "sizes";
  t["syntax"] = "engine";
  json sizes = json::object();
  bool any_add = false, all_d3 = true;
  for (int st = street; st < 3; ++st) {
    for (int p = 0; p < 2; ++p) any_add = any_add || eff_add[st][p];
    all_d3 = all_d3 && eff_d3[st];
  }
  for (int st = street; st < 3; ++st) {
    json arr = json::array();
    for (int i = 0; i < 2; ++i) {
      const int p = i == oop ? 0 : 1;
      json e = {{"seat", seats[i].id},
                {"bet", engine_text(sz[st][i].bet)},
                {"raise", engine_text(sz[st][i].raise)}};
      if (any_add && !eff_add[st][p]) e["add_allin"] = false;
      if (p == 1 && !all_d3 && eff_d3[st]) e["dont_3bet"] = true;
      arr.push_back(e);
    }
    sizes[kStreetNames[st]] = arr;
  }
  json dk = json::object();
  for (int st = street + 1; st < 3; ++st)
    dk[kStreetNames[st]] = !donk[st].given ? "" : donk[st].none ? "none" : engine_text(donk[st].sizes);
  if (!dk.empty()) sizes["donk"] = dk;
  t["sizes"] = sizes;
  t["add_allin_spr"] = add_spr;
  t["force_allin_spr"] = force_spr;
  t["merging"] = merging;
  if (thr_pct) t["allin_threshold_pct_stack"] = *thr_pct;
  if (any_add) {
    t["add_allin"] = json::object();
    if (add_max_pct) t["add_allin"]["max_pot_pct"] = *add_max_pct;
  }
  if (raise_cap) {
    json rc = json::array();
    for (int v : *raise_cap) rc.push_back(v < 0 ? json(nullptr) : json(v));
    t["raise_cap"] = rc;
  }
  t["cap_mode"] = cap_mode_text(cap_nl, limit);
  t["dont_3bet"] = all_d3;
  t["force_flop"] = street == 0 ? force_flop : "none";
  if (min_bet) t["min_bet"] = *min_bet;
  if (after_raise)
    t["one_size_after_raise"] = {{"bet", engine_text(after_raise->first)},
                                 {"raise", engine_text(after_raise->second)}};
  json ed_arr = json::array();
  for (const EditIn& ein : edits_in) {
    json ej = json::object();
    ej["at"] = ein.canonical_at;
    // Display-only `note` is excluded from the normalized spot and spot_key (M3); it stays in the stored spot doc.
    switch (ein.op) {
      case TreeEdit::Op::kAddSize:
        ej["op"] = "add_size";
        ej["size"] = engine_text(ein.size);
        break;
      case TreeEdit::Op::kRemoveAction:
        ej["op"] = "remove_action";
        ej["action"] = ein.action;
        break;
      case TreeEdit::Op::kReplaceSizes:
        ej["op"] = "replace_sizes";
        if (ein.has_bet) ej["bet"] = engine_text(ein.bet);
        if (ein.has_raise) ej["raise"] = engine_text(ein.raise);
        if (!ein.seat_id.empty()) ej["seat"] = ein.seat_id;
        if (!(ein.streets[0] && ein.streets[1] && ein.streets[2])) {
          json st_arr = json::array();
          for (int k = 0; k < 3; ++k)
            if (ein.streets[k]) st_arr.push_back(kStreetNames[k]);
          ej["streets"] = std::move(st_arr);
        }
        ej["scope"] = ein.scope == TreeEdit::Scope::kNode ? "node" : "subtree";
        break;
      case TreeEdit::Op::kRaiseCap:
        ej["op"] = "raise_cap";
        ej["cap"] = ein.cap;
        break;
    }
    ed_arr.push_back(std::move(ej));
  }
  t["edits"] = std::move(ed_arr);
  n["tree"] = t;
  res.normalized_json = canonical(n);
  res.spot_key = spot_key_of(hs, res.normalized_json).spot_key;
  res.hu = std::move(hs);
  return res;
}

// A rule's `when` in one form (spot_v2.md §7), from the parsed predicate, so equivalent spellings key alike:
// `facing` always a list in the order unopened, limp, raise, allin; `position` in table order (SB, BB, UTG,
// ..., BTN) and `seat` sorted, both without repeats; unset predicates absent.
static json canonical_when(const mccfr::rules::When& w) {
  json o = json::object();
  auto set_int = [&](const char* k, int v) {
    if (v >= 0) o[k] = v;
  };
  set_int("level", w.level);
  set_int("level_gte", w.level_gte);
  set_int("level_lte", w.level_lte);
  set_int("in_pot_after_gte", w.in_pot_after_gte);
  set_int("in_pot_after_lte", w.in_pot_after_lte);
  set_int("limpers_gte", w.limpers_gte);
  set_int("callers_gte", w.callers_gte);
  if (w.eff_bb_lte >= 0) o["eff_bb_lte"] = w.eff_bb_lte;
  if (w.eff_bb_gte >= 0) o["eff_bb_gte"] = w.eff_bb_gte;
  if (w.ip_vs_aggressor >= 0) o["ip_vs_aggressor"] = w.ip_vs_aggressor == 1;
  if (w.facing != 0) {
    json f = json::array();
    for (int k = 0; k < 4; ++k)
      if ((w.facing >> k) & 1) f.push_back(mccfr::rules::facing_name(mccfr::rules::Facing(k)));
    o["facing"] = f;
  }
  if (!w.position.empty()) {
    const std::vector<std::string> order = mccfr::rules::position_names(mccfr::rules::kMaxSeats);
    std::vector<std::string> p = w.position;
    auto rank = [&](const std::string& x) {
      return std::find(order.begin(), order.end(), x) - order.begin();
    };
    std::sort(p.begin(), p.end(), [&](const std::string& a, const std::string& b) {
      return rank(a) != rank(b) ? rank(a) < rank(b) : a < b;
    });
    p.erase(std::unique(p.begin(), p.end()), p.end());
    o["position"] = p;
  }
  if (!w.seat.empty()) {
    std::vector<std::string> p = w.seat;
    std::sort(p.begin(), p.end());
    p.erase(std::unique(p.begin(), p.end()), p.end());
    o["seat"] = p;
  }
  // MC21a: the aggressor's and the opener's positions, in table order as `position`.
  const std::vector<std::string> order = mccfr::rules::position_names(mccfr::rules::kMaxSeats);
  auto positions = [&](const char* key, std::vector<std::string> p) {
    if (p.empty()) return;
    auto rank = [&](const std::string& x) { return std::find(order.begin(), order.end(), x) - order.begin(); };
    std::sort(p.begin(), p.end(), [&](const std::string& a, const std::string& b) {
      return rank(a) != rank(b) ? rank(a) < rank(b) : a < b;
    });
    p.erase(std::unique(p.begin(), p.end()), p.end());
    o[key] = p;
  };
  positions("aggressor_position", w.aggressor_position);
  positions("opener_position", w.opener_position);
  return o;
}

// MC21a: tree.edits in the normal form (spot_v2.md §7, §5.9; docs/design/mc21.md §6): `at` as a selector with
// every seat (chip paths and seat-less steps resolved in the edited tree), `when` in the rule form, `allow` in
// the order fold, check, call, raise, allin ("max" under pot-limit), sizes in canonical text, `note` and `hint`
// dropped. Order: the patterns in list order, then the node edits stable-sorted by `at`, at each node the menu
// ops (list order) before the raise removes (by rank, without repeats). No order change alters the tree.
static json normalized_edits(const mccfr::rules::RulesSpot& r, const mccfr::rules::CompileResult& cr, bool pot_limit) {
  namespace mr = mccfr::rules;
  static const char* kAllow[] = {"fold", "check", "call", "raise", "allin"};
  struct Item {
    std::string at;
    int cls = 0;   // 0 a pattern, 1 a node menu op, 2 a node raise remove
    int rank = 0;  // raise removes: the rank
    json e;
  };
  std::vector<Item> items;
  for (size_t i = 0; i < r.edits.size(); ++i) {
    const mr::PreflopEdit& x = r.edits[i];
    json e = {{"op", mr::edit_op_name(x.op)}};
    Item it;
    if (x.has_at) {
      it.at = cr.tree.selector(cr.edits[i].node);
      e["at"] = it.at;
    }
    if (x.has_when) e["when"] = canonical_when(x.when);
    switch (x.op) {
      case mr::PreflopEdit::Op::kSetMenu:
        if (x.has_allow) {
          json allow = json::array();
          for (int b = 0; b < 5; ++b)
            if (x.allow & (1u << b)) allow.push_back(b == 4 && pot_limit ? "max" : kAllow[b]);
          e["allow"] = allow;
        }
        if (x.has_raise) {
          json rs = json::array();
          for (const auto& z : x.raise) rs.push_back(mr::raise_size_text(z));
          e["raise"] = rs;
        }
        break;
      case mr::PreflopEdit::Op::kAddSize:
        e["size"] = mr::raise_size_text(x.size);
        break;
      case mr::PreflopEdit::Op::kRemoveAction:
        e["action"] = x.action.text();
        break;
    }
    it.cls = x.pattern() ? 0 : x.raise_remove() ? 2 : 1;
    it.rank = x.raise_remove() ? x.action.rank : 0;
    it.e = std::move(e);
    items.push_back(std::move(it));
  }
  std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
    if ((a.cls == 0) != (b.cls == 0)) return a.cls == 0;
    if (a.cls == 0) return false;  // patterns: list order
    if (a.at != b.at) return a.at < b.at;
    if (a.cls != b.cls) return a.cls < b.cls;
    return a.cls == 2 && a.rank < b.rank;
  });
  json out = json::array();
  for (size_t k = 0; k < items.size(); ++k) {
    if (k > 0 && items[k].cls == 2 && items[k - 1].cls == 2 && items[k].at == items[k - 1].at &&
        items[k].e == out.back())
      continue;  // a repeated raise remove
    out.push_back(std::move(items[k].e));
  }
  return out;
}

// MC6 / PL8: check_preflop and check_preflop_variant (the same since PL8's second slice lifted the PL3r refusals).
static CheckResult check_preflop_impl(const std::string& text) {
  CheckResult res;
  Ctx c{res.diagnostics, ""};
  json root;
  try {
    root = json::parse(text);
  } catch (const json::exception& e) {
    c.err("", std::string("not JSON: ") + e.what());
    return res;
  }
  if (!root.is_object()) {
    c.err("", "not a JSON object");
    return res;
  }
  const json* sp = &root;
  std::string base;
  if (const json* sch = member(root, "schema"); sch && sch->is_string() && (*sch == "gs.spotdoc/1" || *sch == "gs.spot/1")) {
    res.legacy = true;
    c.err("/schema", kLegacySpotMessage);
    return res;
  } else if (sch && sch->is_string() && *sch == "gs.spotdoc/2") {
    sp = member(root, "spot");
    base = "/spot";
    if (!sp || !sp->is_object()) {
      c.err("/spot", "a gs.spotdoc/2 needs a \"spot\" object");
      return res;
    }
    if (const json* s1 = member(*sp, "schema"); s1 && s1->is_string() && *s1 == "gs.spot/1") {
      res.legacy = true;
      c.err("/spot/schema", kLegacySpotMessage);
      return res;
    }
  }
  res.preflop_rooted = true;
  const mccfr::rules::CompileResult cr = mccfr::rules::compile_json(text);
  for (const mccfr::rules::Diagnostic& d : cr.diagnostics) {
    res.diagnostics.push_back({d.severity, d.pointer, d.message, 0});
    if (d.severity >= 2) ++c.errors;
  }
  // PL3r refused Omaha and pot-limit spots here until the preflop engines solved them; PL8's second slice lifted
  // both (docs/design/pl8.md §10.4, §10.6 5): nlhe_mccfr solves Omaha on the variant backend and pot-limit hold'em on
  // the hold'em backend, pushfold_exact refuses Omaha itself.
  if (!cr.ok) {
    const json* tr = member(*sp, "tree");
    const json* kd = tr && tr->is_object() ? member(*tr, "kind") : nullptr;
    if (!(kd && kd->is_string() && *kd == "rules"))  // a postflop tree on a preflop start: name the street too
      c.err(base + "/start/street", "a preflop-rooted spot needs tree.kind \"rules\" and an MCCFR engine "
                                    "(nlhe_mccfr, pushfold_exact); the HU postflop engine starts on the flop, turn "
                                    "or river");
    if (!res.first_error()) c.err(base + "/tree", "the preflop tree could not be compiled");
    return res;
  }
  const json& s = *sp;
  const mccfr::rules::RulesSpot& r = cr.tree.spot();
  // ---- normalized form (spot_v2.md §7)
  json n;
  n["schema"] = "gs.spot/2";
  // PL8: the variant as the rule layer read it, and game.limit for every spot except
  // hold'em no-limit (plo.md §2.1), so no hold'em no-limit key changes.
  const bool pot_limit = r.limit == mccfr::rules::Limit::kPotLimit;
  const std::optional<Variant> var = parse_variant(r.variant);
  const bool omaha = var && *var != Variant::kNlhe;
  n["game"] = {{"variant", r.variant}, {"bb", r.bb}, {"sb", r.sb}, {"chip_unit", r.chip_unit}};
  if (r.variant != "nlhe" || pot_limit) n["game"]["limit"] = pot_limit ? "pl" : "nl";
  n["game"]["ante"] = {{"mode", r.ante_mode == mccfr::rules::AnteMode::kEach ? "each"
                                : r.ante_mode == mccfr::rules::AnteMode::kBb ? "bb" : "none"}};
  if (r.ante_mode != mccfr::rules::AnteMode::kNone) n["game"]["ante"]["amount"] = r.ante;
  json rake = {{"pct", 0}, {"no_flop_no_drop", true}};
  if (const json* g = member(s, "game"); g && g->is_object())
    if (const json* rk = member(*g, "rake"); rk && rk->is_object()) {
      if (const json* x = member(*rk, "pct"); x && x->is_number()) {
        if (x->get<double>() < 0 || x->get<double>() > 100) c.err(base + "/game/rake/pct", "must be from 0 to 100");
        rake["pct"] = *x;
      }
      if (const json* x = member(*rk, "cap"); x && x->is_number()) {
        if (x->get<double>() < 0) c.err(base + "/game/rake/cap", "must not be negative");
        rake["cap"] = *x;
      }
      if (const json* x = member(*rk, "no_flop_no_drop"); x && x->is_boolean()) rake["no_flop_no_drop"] = *x;
      // UA5: cap tiers by players dealt in or who saw the flop (nlhe_mccfr settles them with RakeRule::cap_for).
      if (const std::optional<CapTiersIn> t = read_cap_tiers(c, *rk, base + "/game/rake/cap_tiers", r.seats())) {
        rake["cap_tiers"] = t->to_json();
        // A pot that ends before the flop was seen by no one: tiers by saw_flop never apply to it, `cap` does
        // (spot_v2.md §4). Raked (no flop no drop off) and without a cap, such pots pay the percentage uncapped.
        const json& p = rake["pct"];
        if (t->by_saw_flop && !rake["no_flop_no_drop"].get<bool>() && !rake.contains("cap") && p.is_number() &&
            p.get<double>() > 0)
          c.warn(base + "/game/rake/cap", "no cap: pots that end before the flop are raked uncapped (nobody saw the "
                                          "flop, so no tier by \"saw_flop\" applies to them)");
      }
    }
  n["game"]["rake"] = rake;
  n["seats"] = json::array();
  const json* seats = member(s, "seats");
  std::vector<std::array<float, kNumCombos>> weights(size_t(r.seats()), Range::full().weights());
  bool ranges_ok = true;
  std::vector<std::vector<CardMask>> omaha_support;  // PL8: the non-full Omaha seats' hands
  for (int i = 0; i < r.seats(); ++i) {
    json e = {{"id", r.ids[size_t(i)]}, {"stack", r.stacks[size_t(i)]}};
    const json* sj = seats && seats->is_array() && size_t(i) < seats->size() ? &(*seats)[size_t(i)] : nullptr;
    if (const json* rg = sj ? member(*sj, "range") : nullptr; rg && !rg->is_null()) {
      if (!rg->is_string()) {
        c.err(base + "/seats/" + std::to_string(i) + "/range", "a range is a string");
        ranges_ok = false;
      } else if (omaha) {
        // PL8: an Omaha range in the PLO grammar (plo.md §4), normalized; a full range stays absent. The support (the
        // card masks of the hands with weight > 0) of every non-full seat goes to the dealability search below.
        const std::string ptr = base + "/seats/" + std::to_string(i) + "/range";
        const int k = hole_cards(*var);
        try {
          const PloRangeExpr ex = PloRangeExpr::parse(rg->get<std::string>(), k);
          for (const PloRangeDiagnostic& w : ex.parse_warnings()) c.warn(ptr, w.message);
          if (*var == Variant::kPlo6) {
            // The variant game deals PLO6 from full ranges only (pl8.md §7 decision 4): no 20M-hand evaluation here.
            if (ex.normalized() != PloRangeExpr::parse(std::string(size_t(k), '*'), k).normalized()) {
              c.err(ptr, "PLO6 preflop spots take full ranges only: leave the range out");
              ranges_ok = false;
            }
          } else {
            std::vector<CardMask> support;
            bool all_one = true;
            const PloRangeStats st = ex.for_each([&](HandIndex, const HoleCards& h, float w) {
              support.push_back(h.mask());
              all_one = all_one && w == 1.0f;
            });
            for (const PloRangeDiagnostic& w : st.warnings) c.warn(ptr, w.message);
            const bool full_support = st.hands == binom52(52, k);
            if (st.hands == 0) {
              c.err(ptr, ex.empty_range_error().message);
              ranges_ok = false;
            } else {
              if (!full_support || !all_one) e["range"] = ex.normalized();
              if (!full_support) omaha_support.push_back(std::move(support));
            }
          }
        } catch (const PloRangeError& ex) {
          c.err(ptr, ex.what());
          ranges_ok = false;
        }
      } else {
        try {
          const Range parsed = Range::parse(rg->get<std::string>());
          if (parsed.empty()) c.err(base + "/seats/" + std::to_string(i) + "/range", "the range is empty");
          ranges_ok = ranges_ok && !parsed.empty();
          weights[size_t(i)] = parsed.weights();
          const std::string t = parsed.to_string();
          if (t != Range::full().to_string()) e["range"] = t;
        } catch (const RangeParseError& ex) {
          c.err(base + "/seats/" + std::to_string(i) + "/range", ex.what());
          ranges_ok = false;
        }
      }
    }
    n["seats"].push_back(std::move(e));
  }
  // Every seat is dealt from one deck (true card removal): the ranges must have a deal without a shared card.
  if (ranges_ok) {
    // PL8: Omaha seats by the K-card search (a full seat always deals: the rule layer keeps the seats within the deck).
    const Dealable dealable = omaha ? hands_dealable(omaha_support) : ranges_dealable(weights);
    if (dealable == Dealable::kNo)
      c.err(base + "/seats",
            "the seats' ranges cannot be dealt together: every choice of one hand per seat shares "
            "a card");
    else if (dealable == Dealable::kUnknown)
      c.warn(base + "/seats",
             "could not confirm that the seats' ranges can be dealt together (narrow, overlapping "
             "ranges); the engine checks again when it builds");
  }
  n["start"] = {{"street", "preflop"}};
  json t;
  t["kind"] = "rules";
  t["max_postflop_players"] = r.max_postflop_players;
  t["open_limps"] = r.open_limps;
  // MC20a: tree.capped_raises is written only when it is "rules". "allin" is the default and the only
  // behaviour before MC20a, so a spot without the member or with "allin" normalizes (and keys) exactly as
  // before.
  if (r.capped_raises == mccfr::rules::CappedRaises::kRules) t["capped_raises"] = "rules";
  const json* tj = member(s, "tree");
  json pre = json::array();
  static const char* kAllow[] = {"fold", "check", "call", "raise", "allin"};
  if (const json* pj = tj ? member(*tj, "preflop") : nullptr; pj && pj->is_array()) {
    for (size_t i = 0; i < pj->size() && i < r.preflop.size(); ++i) {
      const json& src = (*pj)[i];
      json e = json::object();
      if (const json* w = member(src, "when"); w && w->is_object() && !w->empty()) {
        const json cw = canonical_when(r.preflop[i].when);
        if (!cw.empty()) e["when"] = cw;
      }
      json allow = json::array();
      for (int b = 0; b < 5; ++b)
        if (r.preflop[i].allow & (1u << b)) allow.push_back(b == 4 && pot_limit ? "max" : kAllow[b]);  // pl3r.md §3.1
      e["allow"] = allow;
      if (!r.preflop[i].raise.empty()) {
        json rs = json::array();
        for (const auto& x : r.preflop[i].raise) rs.push_back(mccfr::rules::raise_size_text(x));
        e["raise"] = rs;
      }
      pre.push_back(std::move(e));
    }
  }
  t["preflop"] = pre;
  // MC21a: omitted when empty, so no spot without edits changes its key.
  if (!r.edits.empty()) t["edits"] = normalized_edits(r, cr, pot_limit);
  json post = json::array();
  if (const json* pj = tj ? member(*tj, "postflop") : nullptr; pj && pj->is_array())
    for (const json& x : *pj) {
      json e = x;
      if (e.is_object()) e.erase("note");
      post.push_back(std::move(e));
    }
  t["postflop"] = post;
  // MC8: the leaf model as the rule layer read it (parse errors are already diagnostics above), every default
  // explicit: an EQR model carries its whole factor table, so the key names the game exactly.
  if (r.leaf.kind == mccfr::rules::LeafKind::kEqr) {
    json hu = json::object(), three = json::object();
    for (int k = 0; k < mccfr::rules::kPotTypes; ++k) {
      const char* name = mccfr::rules::pot_type_name(mccfr::rules::PotType(k));
      hu[name] = r.leaf.eqr.heads_up[size_t(k)];
      three[name] = r.leaf.eqr.three_way[size_t(k)];
    }
    t["leaf_model"] = {{"kind", "eqr"}, {"params", {{"heads_up", hu}, {"three_way", three}}}};
  } else {
    t["leaf_model"] = {{"kind", "equity"}};
  }
  n["tree"] = t;
  if (res.first_error()) return res;
  res.normalized_json = canonical(n);
  res.spot_key = "3:" + sha256_hex(res.normalized_json).substr(0, 32);
  // MC10: every tree.postflop entry is the exact engine's sizes tree at the flop roots it matches. Checked with
  // the projection of each matched root (one root per distinct pot and stack); the first error per entry is
  // reported under /tree/postflop/<r>/tree (or at the entry, naming the root), entries that match no root get
  // an info.
  {
    const mccfr::rules::PreflopTree& ct = cr.tree;
    std::vector<bool> used(r.postflop.size(), false), failed(r.postflop.size(), false);
    std::vector<int> coarse3(r.postflop.size(), 0);  // three-way roots an entry without `players` matches
    std::set<std::tuple<int, int64_t, std::vector<int64_t>>> seen;
    for (int32_t id = 0; id < int32_t(ct.size()); ++id) {
      const mccfr::rules::Node& nd = ct.node(id);
      if (nd.kind != mccfr::rules::NodeKind::kFlopRoot || nd.postflop < 0) continue;
      const size_t e = size_t(nd.postflop);
      used[e] = true;
      if (failed[e]) continue;
      if (nd.live > 3) {
        // MC8: with max_postflop_players above 3 a flop root may be four-way or more; the postflop engines play
        // heads-up (MC10) and three-way (MC14) pots only, so such a root must stay a leaf.
        c.err(base + "/tree/postflop/" + std::to_string(e),
              "matches the " + std::to_string(int(nd.live)) + "-way flop root " + ct.path(id) +
                  "; postflop trees play two or three players: add \"players\": 2 or 3 to this entry's when");
        failed[e] = true;
        continue;
      }
      std::vector<int> live;
      for (int q = 0; q < ct.seats(); ++q)
        if (ct.is_live(id, q)) live.push_back(q);
      if (live.size() < 2) continue;
      if (live.size() == 3 && r.postflop[e].players == 0) ++coarse3[e];
      // The key of a projection: the pot and each live seat's chips at risk (heads-up: the effective stack).
      std::vector<int64_t> risk;
      for (int s : live) {
        int64_t other = 0;
        for (int o : live)
          if (o != s) other = std::max(other, ct.behind(id, o));
        risk.push_back(std::min(ct.behind(id, s), other));
      }
      const int64_t eff = *std::min_element(risk.begin(), risk.end());
      if (!seen.insert({int(e), ct.pot(id), risk}).second) continue;
      const std::string ep = base + "/tree/postflop/" + std::to_string(e);
      std::string proj;
      try {
        proj = postflop_root_spot_n(res.normalized_json, ct, id, kTemplateBoard);
      } catch (const std::exception& ex) {
        c.err(ep, ex.what());
        failed[e] = true;
        continue;
      }
      const CheckResult pr = live.size() == 3 ? check_multiway(proj) : check(proj);
      if (const api::Diagnostic* d = pr.first_error()) {
        const std::string where = " (flop root " + ct.path(id) + ", pot " + std::to_string(ct.pot(id)) +
                                  ", stack " + std::to_string(eff) + ")";
        if (d->pointer.rfind("/tree", 0) == 0) c.err(ep + "/tree" + d->pointer.substr(5), d->message + where);
        else c.err(ep, d->message + where);
        failed[e] = true;
      }
    }
    for (size_t e = 0; e < used.size(); ++e) {
      if (!used[e]) c.info(base + "/tree/postflop/" + std::to_string(e), "matches no flop root of this tree");
      // Coarse by default (mc14.md §3.2): the entry's own sizes are for its heads-up roots.
      if (coarse3[e] > 0)
        c.warn(base + "/tree/postflop/" + std::to_string(e),
               "matches " + std::to_string(coarse3[e]) +
                   " three-way flop root(s) and has no when.players: they play the coarse three-way menu (one "
                   "bet of 50% pot per street, raises all-in), not this entry's sizes; add an entry with "
                   "\"when\": {\"players\": 3} to choose their sizes");
    }
    if (res.first_error()) {
      res.normalized_json.clear();
      res.spot_key.clear();
    }
  }
  return res;
}

CheckResult check_preflop(const std::string& text) { return check_preflop_impl(text); }
CheckResult check_preflop_variant(const std::string& text) { return check_preflop_impl(text); }

// UA5: game.rake of a projected flop root: a flat rake whose cap is the one cap_tiers give this pot (`dealt` players
// dealt in, `saw` of them at the flop), so the projected spot settles as the blueprint's root does.
static json projected_rake(const json& game, int dealt, int saw) {
  json rake = game.contains("rake") && game["rake"].is_object() ? game["rake"] : json::object();
  if (member(rake, "cap_tiers")) {
    const double cap = rake_rule(rake.dump()).cap_for(dealt, saw);
    if (std::isfinite(cap))
      rake["cap"] = cap;
    else
      rake.erase("cap");
  }
  rake.erase("cap_tiers");
  return rake;
}

RakeRule rake_rule(const std::string& rake_json, double chip_unit) {
  const json r = json::parse(rake_json.empty() ? "{}" : rake_json);
  if (!r.is_object()) throw std::invalid_argument("game.rake must be an object");
  if (!(chip_unit > 0)) throw std::invalid_argument("rake_rule: chip_unit must be > 0");
  RakeRule out;
  if (const json* p = member(r, "pct")) out.rate = p->get<double>() / 100.0;
  if (const json* c = member(r, "cap")) out.cap = c->get<double>() / chip_unit;
  if (const json* f = member(r, "no_flop_no_drop")) out.no_flop_no_drop = f->get<bool>();
  if (const json* ct = member(r, "cap_tiers")) {
    const std::string by = ct->at("by").get<std::string>();
    if (by != "dealt" && by != "saw_flop") throw std::invalid_argument("game.rake.cap_tiers.by: " + by);
    out.tier_by = by == "saw_flop" ? RakeTierBy::kSawFlop : RakeTierBy::kDealt;
    const json& ts = ct->at("tiers");
    if (!ts.is_array() || ts.size() > size_t(kMaxRakeTiers))
      throw std::invalid_argument("game.rake.cap_tiers.tiers: at most 10");
    for (const json& t : ts) {
      RakeTier& rt = out.tiers[size_t(out.num_tiers++)];
      rt.players_gte = t.at("players_gte").get<int>();
      rt.cap = t.at("cap").get<double>() / chip_unit;
    }
  }
  if (std::string why = out.validate(); !why.empty()) throw std::invalid_argument("game.rake: " + why);
  return out;
}

const char* const kFullRangeText =
    "22+,A2s+,K2s+,Q2s+,J2s+,T2s+,92s+,82s+,72s+,62s+,52s+,42s+,32s,A2o+,K2o+,Q2o+,J2o+,T2o+,92o+,82o+,72o+,62o+,"
    "52o+,42o+,32o";

std::string postflop_root_spot(const std::string& normalized_spot_json, const mccfr::rules::PreflopTree& tree,
                               int32_t root, const std::string& board, const std::array<std::string, 2>* ranges,
                               const std::string* tree_json) {
  if (root < 0 || size_t(root) >= tree.size()) throw std::invalid_argument("postflop_root_spot: no such node");
  const mccfr::rules::Node& nd = tree.node(root);
  const bool given = tree_json && !tree_json->empty();
  if (nd.kind != mccfr::rules::NodeKind::kFlopRoot || (nd.postflop < 0 && !given))
    throw std::invalid_argument("postflop_root_spot: " + tree.path(root) + " is not a flop root with a postflop tree");
  const json n = json::parse(normalized_spot_json);
  json sizes;
  if (given) {
    // MC11: a chosen tree (Solution::project's ProjectQuery::tree_json) instead of the entry's.
    sizes = json::parse(*tree_json);
    if (!sizes.is_object()) throw std::invalid_argument("postflop_root_spot: the tree must be a JSON object");
  } else {
    const json& post = n.at("tree").at("postflop");
    if (!post.is_array() || size_t(nd.postflop) >= post.size() || !post[size_t(nd.postflop)].is_object() ||
        !post[size_t(nd.postflop)].contains("tree"))
      throw std::invalid_argument("postflop_root_spot: tree.postflop entry " + std::to_string(nd.postflop) +
                                  " has no sizes tree");
    sizes = post[size_t(nd.postflop)]["tree"];
  }
  int live[2], nl = 0;
  for (int q = 0; q < tree.seats() && nl < 2; ++q)
    if (tree.is_live(root, q)) live[nl++] = q;
  if (nl != 2) throw std::invalid_argument("postflop_root_spot: a flop root must have two live seats");
  const auto commit = tree.commit(root);
  const auto dead = tree.dead();
  const int64_t eff = std::min(tree.behind(root, live[0]), tree.behind(root, live[1]));
  json sp;
  sp["schema"] = "gs.spot/2";
  const json& g = n.at("game");
  sp["game"] = {{"variant", "nlhe"}, {"bb", g.at("bb")}, {"sb", g.at("sb")}, {"chip_unit", g.at("chip_unit")}};
  // PL8: the betting limit (absent for hold'em no-limit, so those projections are unchanged). The projection stays a
  // hold'em spot: its tree is a betting tree and its cards never matter (an Omaha root projects to its tree too).
  if (const json* lim = member(g, "limit")) sp["game"]["limit"] = *lim;
  sp["game"]["rake"] = projected_rake(g, tree.seats(), 2);  // UA5: the tiers' cap for this pot
  const json& seats = n.at("seats");
  sp["seats"] = json::array();
  for (int k = 0; k < 2; ++k) {
    const int s = live[k];
    json e = {{"id", seats.at(size_t(s)).at("id")}, {"stack", eff}, {"committed", commit[size_t(s)] + dead[size_t(s)]}};
    e["range"] = ranges && !(*ranges)[size_t(k)].empty() ? (*ranges)[size_t(k)] : std::string(kFullRangeText);
    sp["seats"].push_back(std::move(e));
  }
  sp["start"] = {{"street", "flop"}, {"board", board}, {"pot", tree.pot(root)}};
  sp["tree"] = std::move(sizes);
  return sp.dump();
}

HuSpot compile(const std::string& json_text) {
  CheckResult r = check(json_text);
  if (const api::Diagnostic* e = r.first_error()) throw SpotError(e->pointer, e->message);
  if (!r.hu) throw SpotError("/seats", "the HU postflop engine needs exactly 2 seats");
  if (r.hu->variant != Variant::kNlhe)
    throw SpotError("/game/variant", hu_variant_message(r.hu->variant));  // PL4b
  return std::move(*r.hu);
}

// ---------------------------------------------------------------------------------------------------------
// MC14: three-seat postflop spots and three-way flop roots

std::string postflop_root_spot_n(const std::string& normalized_spot_json, const mccfr::rules::PreflopTree& tree,
                                 int32_t root, const std::string& board, const std::vector<std::string>* ranges,
                                 const std::string* tree_json) {
  if (root < 0 || size_t(root) >= tree.size()) throw std::invalid_argument("postflop_root_spot: no such node");
  const mccfr::rules::Node& nd = tree.node(root);
  std::vector<int> live;
  for (int q = 0; q < tree.seats(); ++q)
    if (tree.is_live(root, q)) live.push_back(q);
  if (live.size() == 2) {
    std::array<std::string, 2> r2;
    if (ranges && ranges->size() == 2) r2 = {(*ranges)[0], (*ranges)[1]};
    return postflop_root_spot(normalized_spot_json, tree, root, board, ranges ? &r2 : nullptr, tree_json);
  }
  const bool given = tree_json && !tree_json->empty();
  if (nd.kind != mccfr::rules::NodeKind::kFlopRoot || (nd.postflop < 0 && !given))
    throw std::invalid_argument("postflop_root_spot: " + tree.path(root) + " is not a flop root with a postflop tree");
  if (live.size() != 3) throw std::invalid_argument("postflop_root_spot: a flop root must have two or three live seats");
  const json n = json::parse(normalized_spot_json);
  json sizes;
  if (given) {
    sizes = json::parse(*tree_json);
    if (!sizes.is_object()) throw std::invalid_argument("postflop_root_spot: the tree must be a JSON object");
  } else {
    const json& post = n.at("tree").at("postflop");
    if (!post.is_array() || size_t(nd.postflop) >= post.size() || !post[size_t(nd.postflop)].is_object() ||
        !post[size_t(nd.postflop)].contains("tree"))
      throw std::invalid_argument("postflop_root_spot: tree.postflop entry " + std::to_string(nd.postflop) +
                                  " has no sizes tree");
    // Coarse by default (review fix, mc14.md §3.2): an entry without `players` gives three-way roots the coarse
    // three-way menu, not its own (heads-up) sizes; an entry with "players": 3 chooses them.
    const bool any_players =
        size_t(nd.postflop) < tree.spot().postflop.size() && tree.spot().postflop[size_t(nd.postflop)].players == 0;
    sizes = any_players ? json::parse(kCoarseThreeWayTree) : post[size_t(nd.postflop)]["tree"];
  }
  const auto commit = tree.commit(root);
  const auto dead = tree.dead();
  json sp;
  sp["schema"] = "gs.spot/2";
  const json& g = n.at("game");
  sp["game"] = {{"variant", "nlhe"}, {"bb", g.at("bb")}, {"sb", g.at("sb")}, {"chip_unit", g.at("chip_unit")}};
  if (const json* lim = member(g, "limit")) sp["game"]["limit"] = *lim;  // PL8, as postflop_root_spot
  sp["game"]["rake"] = projected_rake(g, tree.seats(), int(live.size()));  // UA5: the tiers' cap for this pot
  const json& seats = n.at("seats");
  sp["seats"] = json::array();
  for (size_t k = 0; k < live.size(); ++k) {
    const int s = live[k];
    int64_t other = 0;
    for (int o : live)
      if (o != s) other = std::max(other, tree.behind(root, o));
    const int64_t behind = std::min(tree.behind(root, s), other);
    json e = {{"id", seats.at(size_t(s)).at("id")}, {"stack", behind},
              {"committed", commit[size_t(s)] + dead[size_t(s)]}};
    e["range"] = ranges && k < ranges->size() && !(*ranges)[k].empty() ? (*ranges)[k] : std::string(kFullRangeText);
    sp["seats"].push_back(std::move(e));
  }
  sp["start"] = {{"street", "flop"}, {"board", board}, {"pot", tree.pot(root)}};
  sp["tree"] = std::move(sizes);
  return sp.dump();
}

const char* const kCoarseThreeWayTree =
    R"({"kind":"sizes","syntax":"engine","sizes":{)"
    R"("flop":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
    R"("turn":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
    R"("river":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}]}})";

namespace {

// The role names of a pot of `players` seats in postflop order.
std::vector<std::string> role_names(int players) {
  if (players == 2) return {"OOP", "IP"};
  return {"OOP", "MID", "IP"};
}

// The multiway sizes tree (`t` = the spot's `tree` object) into `cfg` (sizes, thresholds, caps; engine chips) and
// its normalized form into `out`. `ids` are the seats' ids (entries may name a seat by id or a role); `street` the
// first street of the tree. Errors at c (pointers relative to "/tree").
void parse_multiway_tree(Ctx& c, const json& t, const std::vector<std::string>& ids, int street, double chip_unit,
                         MultiwayConfig& cfg, json& out) {
  const int players = int(ids.size());
  unknown_keys(c, t, "/tree",
               {"kind", "syntax", "sizes", "add_allin_spr", "force_allin_spr", "merging", "allin_threshold_pct_stack",
                "add_allin", "raise_cap", "cap_mode", "dont_3bet", "force_flop", "min_bet", "one_size_after_raise",
                "edits"});
  // Heads-up-only options: refused unless at their defaults (a heads-up tree written out in full carries them).
  if (const json* v = member(t, "dont_3bet"); v && !(v->is_boolean() && !v->get<bool>()))
    c.err("/tree/dont_3bet", "not supported in a multiway tree");
  if (const json* v = member(t, "force_flop"); v && !(v->is_string() && *v == "none"))
    c.err("/tree/force_flop", "not supported in a multiway tree");
  if (const json* v = member(t, "min_bet"); v && !(v->is_number() && v->get<double>() == 0))
    c.err("/tree/min_bet", "not supported in a multiway tree");
  if (member(t, "one_size_after_raise")) c.err("/tree/one_size_after_raise", "not supported in a multiway tree");
  if (const json* v = member(t, "edits"); v && !(v->is_array() && v->empty()))
    c.err("/tree/edits", "tree edits are not supported in a multiway tree");
  bool pio = true;
  if (const json* sy = member(t, "syntax")) {
    if (!sy->is_string() || (*sy != "pio" && *sy != "engine"))
      c.err("/tree/syntax", "must be \"pio\" or \"engine\"");
    else
      pio = *sy == "pio";
  }
  auto sizes_of = [&](const json& o, const char* key, const std::string& ptr, bool raise) -> std::vector<SizeExpr> {
    const json* v = member(o, key);
    if (!v) return {};
    if (!v->is_string()) {
      c.err(ptr, "must be a string of comma-separated sizes");
      return {};
    }
    SizeList l = parse_size_list(v->get_ref<const std::string&>(), raise, pio);
    if (!l.ok()) c.err(ptr, l.error);
    return l.items;
  };
  const std::vector<std::string> roles = role_names(players);
  std::array<std::vector<SeatSizesIn>, 3> sz;
  for (auto& v : sz) v.assign(size_t(players), SeatSizesIn{});
  std::array<DonkIn, 3> donk;
  const json* sizes = member(t, "sizes");
  if (!sizes || !sizes->is_object()) {
    c.err("/tree/sizes", "missing or not an object");
  } else {
    unknown_keys(c, *sizes, "/tree/sizes", {"flop", "turn", "river", "donk"});
    for (int st = 0; st < 3; ++st) {
      const std::string sp = std::string("/tree/sizes/") + kStreetNames[st];
      const json* arr = member(*sizes, kStreetNames[st]);
      if (!arr) continue;
      if (!arr->is_array()) {
        c.err(sp, "must be an array of {seat, bet, raise}");
        continue;
      }
      std::set<int> seen;
      for (size_t i = 0; i < arr->size(); ++i) {
        const json& e = (*arr)[i];
        const std::string ep = sp + "/" + std::to_string(i);
        if (!e.is_object()) {
          c.err(ep, "must be an object {seat, bet, raise}");
          continue;
        }
        unknown_keys(c, e, ep, {"seat", "role", "bet", "raise", "add_allin", "dont_3bet"});
        const json* seat = member(e, "seat");
        const json* role = member(e, "role");
        int si = -1;
        if (seat && role) {
          c.err(ep, "give \"seat\" or \"role\", not both");
        } else if (role) {
          for (size_t r = 0; r < roles.size(); ++r)
            if (role->is_string() && *role == roles[r]) si = int(r);
          if (si < 0) {
            std::string names;
            for (const auto& r : roles) names += (names.empty() ? "\"" : ", \"") + r + "\"";
            c.err(ep + "/role", "must be one of " + names + " in a " + std::to_string(players) + "-way pot");
          }
        } else {
          if (seat && seat->is_string())
            for (size_t k = 0; k < ids.size(); ++k)
              if (*seat == ids[k]) si = int(k);
          if (si < 0) c.err(ep + "/seat", "unknown seat id");
        }
        if (si >= 0 && !seen.insert(si).second) {
          c.err(ep + (role ? "/role" : "/seat"), "seat listed twice on the " + std::string(kStreetNames[st]));
          si = -1;
        }
        if (const json* d3 = member(e, "dont_3bet"); d3 && !(d3->is_boolean() && !d3->get<bool>()))
          c.err(ep + "/dont_3bet", "not supported in a multiway tree");
        SeatSizesIn in;
        in.index = int(i);
        in.bet = sizes_of(e, "bet", ep + "/bet", false);
        in.raise = sizes_of(e, "raise", ep + "/raise", true);
        if (const json* b = member(e, "add_allin")) {
          if (!b->is_boolean())
            c.err(ep + "/add_allin", "must be true or false");
          else
            in.add_allin = b->get<bool>();
        }
        if (si >= 0) sz[size_t(st)][size_t(si)] = in;
      }
      if (st < street && !arr->empty()) c.warn(sp, "ignored: the spot starts on the " + std::string(kStreetNames[street]));
    }
    if (const json* dk = member(*sizes, "donk")) {
      if (!dk->is_object()) {
        c.err("/tree/sizes/donk", "must be an object {turn, river}");
      } else {
        unknown_keys(c, *dk, "/tree/sizes/donk", {"turn", "river"});
        for (int st = 1; st < 3; ++st) {
          const std::string dp = std::string("/tree/sizes/donk/") + kStreetNames[st];
          const json* v = member(*dk, kStreetNames[st]);
          if (!v) continue;
          if (!v->is_string()) {
            c.err(dp, "must be a string");
            continue;
          }
          const std::string tl = trim_lower(*v);
          if (tl.empty()) continue;
          donk[size_t(st)].given = true;
          if (tl == "none") {
            donk[size_t(st)].none = true;
          } else {
            SizeList l = parse_size_list(v->get_ref<const std::string&>(), false, pio);
            if (!l.ok()) c.err(dp, l.error);
            donk[size_t(st)].sizes = l.items;
          }
        }
      }
    }
  }
  // MID without an entry of its own plays IP's sizes (the coarse three-way default: one menu for everyone).
  if (players == 3)
    for (int st = 0; st < 3; ++st)
      if (sz[size_t(st)][1].index < 0 && sz[size_t(st)][2].index >= 0) {
        sz[size_t(st)][1] = sz[size_t(st)][2];
      }
  const double add_spr = number(c, t, "add_allin_spr", "/tree/add_allin_spr", 0, 0, false);
  const double force_spr = number(c, t, "force_allin_spr", "/tree/force_allin_spr", 0, 0, false);
  const double merging = number(c, t, "merging", "/tree/merging", 0, 0, false);
  std::optional<double> thr_pct, add_max_pct;
  if (member(t, "allin_threshold_pct_stack"))
    thr_pct = number(c, t, "allin_threshold_pct_stack", "/tree/allin_threshold_pct_stack", 100, 0, false, 100);
  bool add_allin_on = false;
  if (const json* aa = member(t, "add_allin")) {
    if (!aa->is_object()) {
      c.err("/tree/add_allin", "must be null or an object {max_pot_pct}");
    } else {
      unknown_keys(c, *aa, "/tree/add_allin", {"max_pot_pct"});
      add_allin_on = true;
      if (member(*aa, "max_pot_pct"))
        add_max_pct = number(c, *aa, "max_pot_pct", "/tree/add_allin/max_pot_pct", 0, 0, false);
    }
  }
  std::optional<std::array<int, 3>> raise_cap;
  if (const json* rc = member(t, "raise_cap")) {
    if (!rc->is_array() || rc->size() != 3) {
      c.err("/tree/raise_cap", "must be null or three entries [flop, turn, river]");
    } else {
      std::array<int, 3> caps{-1, -1, -1};
      bool ok = true;
      for (int i = 0; i < 3; ++i) {
        const json& x = (*rc)[size_t(i)];
        if (x.is_null()) continue;
        if (!x.is_number_integer() || x.get<int64_t>() < 0 || x.get<int64_t>() > 1000)
          ok = false;
        else
          caps[size_t(i)] = int(x.get<int64_t>());
      }
      if (!ok)
        c.err("/tree/raise_cap", "entries must be null or integers >= 0");
      else if (caps != std::array<int, 3>{-1, -1, -1})
        raise_cap = caps;
    }
  }
  const bool cap_nl = parse_cap_mode(c, t, cfg.limit, true);
  // Pot-limit diagnostics (PL3; plo.md §5.3): as heads-up, but no geometric bound (the stacks differ by seat).
  if (cfg.limit == BetLimit::kPotLimit) {
    const GeoBound none{};
    std::vector<std::string> entry_add;
    for (int st = street; st < 3; ++st)
      for (int p = 0; p < players; ++p) {
        const SeatSizesIn& in = sz[size_t(st)][size_t(p)];
        if (in.index < 0) continue;
        if (p + 1 < players && in.index == sz[size_t(st)][size_t(p + 1)].index) continue;  // MID playing IP's entry
        const std::string ep = std::string("/tree/sizes/") + kStreetNames[st] + "/" + std::to_string(in.index);
        pot_limit_size_diags(c, ep + "/bet", in.bet, false, none, st, st);
        pot_limit_size_diags(c, ep + "/raise", in.raise, true, none, st, st);
        if (in.add_allin.value_or(false) && !add_allin_on) entry_add.push_back(ep);
      }
    for (int st = street + 1; st < 3; ++st)
      if (donk[size_t(st)].given && !donk[size_t(st)].none)
        pot_limit_size_diags(c, std::string("/tree/sizes/donk/") + kStreetNames[st], donk[size_t(st)].sizes, false,
                             none, st, st);
    pot_limit_allin_diags(c, add_spr, force_spr, add_allin_on, thr_pct, entry_add);
  }
  // ---- compile
  cfg.initial_street = Street(street);
  cfg.players = players;
  cfg.add_allin_threshold = add_spr;
  cfg.force_allin_threshold = force_spr;
  cfg.merging_threshold = merging;
  if (raise_cap) cfg.max_raises = *raise_cap;
  cfg.cap_allin = raise_cap.has_value() && cap_nl;
  if (thr_pct) cfg.allin_threshold = *thr_pct / 100.0;
  if (add_max_pct) cfg.add_allin_max_pot = *add_max_pct / 100.0;
  bool any_add = false;
  for (int st = street; st < 3; ++st) {
    for (int p = 0; p < players; ++p) {
      const SeatSizesIn& in = sz[size_t(st)][size_t(p)];
      const std::string ep = std::string("/tree/sizes/") + kStreetNames[st] + "/" + std::to_string(std::max(in.index, 0));
      try {
        cfg.sizes[size_t(st)][size_t(p)].bet = to_bet_sizes(in.bet, chip_unit);
      } catch (const std::invalid_argument& e) {
        c.err(ep + "/bet", e.what());
      }
      try {
        cfg.sizes[size_t(st)][size_t(p)].raise = to_bet_sizes(in.raise, chip_unit);
      } catch (const std::invalid_argument& e) {
        c.err(ep + "/raise", e.what());
      }
      cfg.add_allin[size_t(st)][size_t(p)] = in.add_allin.value_or(add_allin_on);
      any_add = any_add || cfg.add_allin[size_t(st)][size_t(p)];
    }
    if (st > street && donk[size_t(st)].given) {
      try {
        cfg.donk_sizes[size_t(st)] =
            donk[size_t(st)].none ? std::vector<BetSize>{} : to_bet_sizes(donk[size_t(st)].sizes, chip_unit);
      } catch (const std::invalid_argument& e) {
        c.err(std::string("/tree/sizes/donk/") + kStreetNames[st], e.what());
      }
    }
  }
  // ---- normalized form
  out = json::object();
  out["kind"] = "sizes";
  out["syntax"] = "engine";
  json sj = json::object();
  for (int st = street; st < 3; ++st) {
    json arr = json::array();
    for (int p = 0; p < players; ++p) {
      const SeatSizesIn& in = sz[size_t(st)][size_t(p)];
      json e = {{"seat", ids[size_t(p)]}, {"bet", engine_text(in.bet)}, {"raise", engine_text(in.raise)}};
      if (any_add && !cfg.add_allin[size_t(st)][size_t(p)]) e["add_allin"] = false;
      arr.push_back(e);
    }
    sj[kStreetNames[st]] = arr;
  }
  json dk = json::object();
  for (int st = street + 1; st < 3; ++st)
    dk[kStreetNames[st]] = !donk[size_t(st)].given ? "" : donk[size_t(st)].none ? "none" : engine_text(donk[size_t(st)].sizes);
  if (!dk.empty()) sj["donk"] = dk;
  out["sizes"] = sj;
  out["add_allin_spr"] = add_spr;
  out["force_allin_spr"] = force_spr;
  out["merging"] = merging;
  if (thr_pct) out["allin_threshold_pct_stack"] = *thr_pct;
  if (any_add) {
    out["add_allin"] = json::object();
    if (add_max_pct) out["add_allin"]["max_pot_pct"] = *add_max_pct;
  }
  if (raise_cap) {
    json rc = json::array();
    for (int v : *raise_cap) rc.push_back(v < 0 ? json(nullptr) : json(v));
    out["raise_cap"] = rc;
  }
  out["cap_mode"] = cap_mode_text(cap_nl, cfg.limit);
}

}  // namespace

CheckResult check_multiway(const std::string& text) {
  CheckResult res;
  Ctx c{res.diagnostics, ""};
  res.multiway = true;
  json root;
  try {
    root = json::parse(text);
  } catch (const json::exception& e) {
    c.err("", std::string("not JSON: ") + e.what());
    return res;
  }
  const json* sp = &root;
  if (const json* sch = member(root, "schema"); sch && sch->is_string() && *sch == "gs.spotdoc/2") {
    sp = member(root, "spot");
    if (!sp || !sp->is_object()) {
      c.err("/spot", "a gs.spotdoc/2 needs a \"spot\" object");
      return res;
    }
    c.prefix = "/spot";
  }
  const json& s = *sp;
  if (const json* sch = member(s, "schema"); !sch || !sch->is_string() || *sch != "gs.spot/2") {
    c.err("/schema", "expected \"gs.spot/2\"");
    return res;
  }
  unknown_keys(c, s, "", {"schema", "game", "seats", "start", "tree"});
  // ---- game (as the heads-up spot's)
  double bb = 1, chip_unit = 1, rake_pct = 0, sb = -1, ante_amount = 0;
  BetLimit limit = BetLimit::kNoLimit;
  std::string ante_mode = "none";
  bool no_flop_no_drop = true;
  std::optional<double> rake_cap;
  std::optional<CapTiersIn> cap_tiers;  // UA5
  std::optional<double> tier_cap;
  const json* game = member(s, "game");
  if (!game || !game->is_object()) {
    c.err("/game", "missing or not an object");
  } else {
    unknown_keys(c, *game, "/game", {"variant", "limit", "chip_unit", "bb", "sb", "ante", "rake"});
    const json* var = member(*game, "variant");
    if (!var || !var->is_string() || *var != "nlhe") c.err("/game/variant", "nlhe_mccfr supports \"nlhe\" only");
    limit = parse_game_limit(c, *game);
    if (!member(*game, "bb")) c.err("/game/bb", "missing");
    bb = number(c, *game, "bb", "/game/bb", 1, 0, true);
    chip_unit = number(c, *game, "chip_unit", "/game/chip_unit", 1, 0, true);
    if (member(*game, "sb")) sb = number(c, *game, "sb", "/game/sb", -1, 0, false);
    if (const json* an = member(*game, "ante"); an && an->is_object()) {
      unknown_keys(c, *an, "/game/ante", {"mode", "amount"});
      if (const json* md = member(*an, "mode"); md && md->is_string() && (*md == "none" || *md == "each" || *md == "bb"))
        ante_mode = *md;
      else
        c.err("/game/ante/mode", "must be \"none\", \"each\" or \"bb\"");
      ante_amount = number(c, *an, "amount", "/game/ante/amount", 0, 0, false);
    } else if (member(*game, "ante")) {
      c.err("/game/ante", "must be an object {mode, amount}");
    }
    if (const json* rake = member(*game, "rake")) {
      if (!rake->is_object()) {
        c.err("/game/rake", "must be an object {pct, cap, no_flop_no_drop}");
      } else {
        unknown_keys(c, *rake, "/game/rake", {"pct", "cap", "no_flop_no_drop", "cap_tiers"});
        rake_pct = number(c, *rake, "pct", "/game/rake/pct", 0, 0, false, 100);
        if (member(*rake, "cap")) rake_cap = number(c, *rake, "cap", "/game/rake/cap", 0, 0, false);
        if (const json* nf = member(*rake, "no_flop_no_drop")) {
          if (!nf->is_boolean()) c.err("/game/rake/no_flop_no_drop", "must be true or false");
          else no_flop_no_drop = nf->get<bool>();
        }
        // UA5: tiers by players who saw the flop give a three-way postflop spot one cap (all its seats saw it).
        const json* sj = member(s, "seats");
        const int nseats = sj && sj->is_array() ? int(sj->size()) : 0;
        cap_tiers = read_cap_tiers(c, *rake, "/game/rake/cap_tiers", nseats);
        bool tier_applied = false;
        if (cap_tiers)
          tier_cap = postflop_tier_cap(c, *cap_tiers, rake_cap, nseats > 0 ? nseats : 3, rake_pct,
                                       "/game/rake/cap_tiers", &tier_applied);
      }
    }
  }
  if (sb < 0) sb = std::floor(bb / 2 / chip_unit + 1e-9) * chip_unit;
  // ---- seats
  std::vector<SeatIn> seats;
  std::vector<Range> ranges;
  const json* seats_j = member(s, "seats");
  if (!seats_j || !seats_j->is_array()) {
    c.err("/seats", "missing or not an array");
    return res;
  }
  for (size_t i = 0; i < seats_j->size(); ++i) {
    const json& p = (*seats_j)[i];
    const std::string ptr = "/seats/" + std::to_string(i);
    SeatIn seat;
    if (!p.is_object()) {
      c.err(ptr, "must be an object {id, stack, range, committed}");
      seats.push_back(seat);
      ranges.emplace_back();
      continue;
    }
    unknown_keys(c, p, ptr, {"id", "stack", "range", "committed"});
    const json* id = member(p, "id");
    if (!id || !id->is_string() || id->get_ref<const std::string&>().size() > 16 ||
        !valid_seat_id_chars(id->get_ref<const std::string&>()))
      c.err(ptr + "/id", "seat id must be 1-16 letters, digits, '_' or '+', starting with a letter");
    else
      seat.id = *id;
    if (!member(p, "stack")) c.err(ptr + "/stack", "missing");
    // 0 = all-in before the spot (a three-way flop root after a short all-in): the seat never acts.
    seat.stack = number(c, p, "stack", ptr + "/stack", 0, 0, false);
    if (const json* cm = member(p, "committed")) {
      if (!cm->is_number() || !(cm->get<double>() >= 0) || !std::isfinite(cm->get<double>()))
        c.err(ptr + "/committed", "must be a number >= 0");
      else
        seat.committed = cm->get<double>();
    }
    Range r;
    const json* rg = member(p, "range");
    if (!rg || !rg->is_string()) {
      c.err(ptr + "/range", "missing range for seat " + seat.id);
    } else {
      try {
        r = Range::parse(rg->get_ref<const std::string&>());
        if (r.empty()) c.err(ptr + "/range", "empty range");
      } catch (const RangeParseError& e) {
        c.err(ptr + "/range", e.what());
      }
    }
    seats.push_back(seat);
    ranges.push_back(r);
  }
  if (seats.size() != 3)
    c.err("/seats", "nlhe_mccfr solves postflop-rooted spots of exactly 3 seats (got " + std::to_string(seats.size()) +
                        "); heads-up spots belong to hu_postflop");
  if (std::count_if(seats.begin(), seats.end(), [](const SeatIn& si) { return si.stack > 0; }) < 2)
    c.err("/seats", "two or more seats need chips behind");
  for (size_t i = 0; i < seats.size(); ++i)
    for (size_t k = 0; k < i; ++k)
      if (!seats[i].id.empty() && seats[i].id == seats[k].id)
        c.err("/seats/" + std::to_string(i) + "/id", "duplicate seat id \"" + seats[i].id + "\"");
  // ---- start
  int street = -1;
  std::vector<Card> board;
  double pot = 0;
  const json* start = member(s, "start");
  if (!start || !start->is_object()) {
    c.err("/start", "missing or not an object");
  } else {
    unknown_keys(c, *start, "/start", {"street", "board", "pot"});
    const json* st = member(*start, "street");
    if (!st || !st->is_string() || (street = street_of(*st)) < 0)
      c.err("/start/street", "must be \"flop\", \"turn\" or \"river\" (a preflop start is a rules tree)");
    const json* bd = member(*start, "board");
    std::optional<std::vector<Card>> cards;
    if (bd && bd->is_string()) {
      const std::string& b = bd->get_ref<const std::string&>();
      std::vector<Card> v;
      bool ok = b.size() % 2 == 0 && b.size() <= 10;
      for (size_t i = 0; ok && i < b.size(); i += 2) {
        ok = std::string("23456789TJQKA").find(b[i]) != std::string::npos &&
             std::string("cdhs").find(b[i + 1]) != std::string::npos;
        if (ok) v.push_back(*parse_card(b.substr(i, 2)));
      }
      if (ok) cards = std::move(v);
    }
    if (!cards) {
      c.err("/start/board", "missing or malformed (cards like Qs, Th, 2c)");
    } else {
      board = *cards;
      std::set<Card> u(board.begin(), board.end());
      if (u.size() != board.size()) {
        c.err("/start/board", "duplicate card on the board");
        board.clear();
      } else if (street >= 0 && int(board.size()) != 3 + street) {
        c.err("/start/board", "a " + std::string(kStreetNames[street]) + " spot needs " + std::to_string(3 + street) +
                                  " board cards, got " + std::to_string(board.size()));
        board.clear();
      }
    }
    if (!member(*start, "pot")) c.err("/start/pot", "missing");
    pot = number(c, *start, "pot", "/start/pot", 0, 0, true);
  }
  // Chips: every amount a multiple of the chip unit.
  for (size_t i = 0; i < seats.size(); ++i)
    if (seats[i].stack > 0 && !multiple_of(seats[i].stack, chip_unit))
      c.err("/game/chip_unit", "stack " + fmt(seats[i].stack) + " is not a multiple of the chip unit " + fmt(chip_unit));
  if (pot > 0 && !multiple_of(pot, chip_unit))
    c.err("/game/chip_unit", "pot " + fmt(pot) + " is not a multiple of the chip unit " + fmt(chip_unit));
  double total = pot;
  for (const SeatIn& si : seats) total += si.stack;
  if (total / chip_unit > double(1 << 30)) c.err("/start/pot", "pot + stacks exceed the engine's limit of 2^30 chip units");
  // seats[].committed: display only, as in a heads-up spot (dead money = pot - sum).
  bool any_committed = false;
  double committed_sum = 0;
  for (const SeatIn& si : seats)
    if (si.committed) {
      any_committed = true;
      committed_sum += *si.committed;
    }
  if (any_committed && committed_sum > pot * (1 + 1e-12))
    c.warn("/seats", "committed amounts sum to " + fmt(committed_sum) + ", more than the pot " + fmt(pot));
  // Ranges against the board, and one deal of the three hands together (true card removal).
  if (!board.empty() && c.errors == 0) {
    std::vector<std::array<float, kNumCombos>> w;
    const CardMask bm = mask_of(board);
    for (size_t i = 0; i < ranges.size(); ++i) {
      std::array<float, kNumCombos> x = ranges[i].weights();
      for (int k = 0; k < kNumCombos; ++k)
        if (combo_mask(k) & bm) x[size_t(k)] = 0;
      if (std::all_of(x.begin(), x.end(), [](float v) { return !(v > 0); }))
        c.err("/seats/" + std::to_string(i) + "/range", "every combo of the range conflicts with the board");
      w.push_back(x);
    }
    if (c.errors == 0) {
      const Dealable d = ranges_dealable(w);
      if (d == Dealable::kNo)
        c.err("/seats", "the seats' ranges cannot be dealt together with the board: every choice of one hand per "
                        "seat shares a card");
      else if (d == Dealable::kUnknown)
        c.warn("/seats", "could not confirm that the seats' ranges can be dealt together; the engine checks again");
    }
  }
  // ---- tree
  MultiwayConfig cfg;
  cfg.limit = limit;
  json tree_norm;
  const json* tree = member(s, "tree");
  std::vector<std::string> ids;
  for (const SeatIn& si : seats) ids.push_back(si.id);
  if (!tree || !tree->is_object()) {
    c.err("/tree", "missing or not an object");
  } else if (const json* kd = member(*tree, "kind"); !kd || !kd->is_string() || *kd != "sizes") {
    c.err("/tree/kind", "a postflop-rooted spot needs tree.kind \"sizes\"");
  } else if (seats.size() == 3 && street >= 0) {
    parse_multiway_tree(c, *tree, ids, street, chip_unit, cfg, tree_norm);
  }
  if (c.errors > 0) return res;
  cfg.starting_pot = int32_t(std::llround(pot / chip_unit));
  for (size_t i = 0; i < seats.size(); ++i) cfg.stack[i] = int32_t(std::llround(seats[i].stack / chip_unit));
  try {
    const MwTreeCount cnt = count_multiway_nodes(cfg, kMaxTemplateNodes);
    if (cnt.exceeded) {
      res.tree_too_large = true;
      c.err("/tree", "tree too large: more than " + std::to_string(kMaxTemplateNodes) +
                         " betting nodes (use fewer sizes or a raise cap)");
    } else {
      res.template_nodes = cnt.nodes;
    }
  } catch (const std::invalid_argument& e) {
    c.err("/tree", e.what());
  }
  if (c.errors > 0) return res;
  // ---- normalized form
  std::sort(board.begin(), board.begin() + 3, [](Card a, Card b) { return a > b; });
  MultiwaySpot mw;
  mw.players = int(seats.size());
  mw.street = Street(street);
  mw.board = board;
  mw.chip_unit = chip_unit;
  mw.bb = bb;
  mw.pot = pot;
  mw.rake_pct = rake_pct;
  mw.rake_cap = cap_tiers ? tier_cap : rake_cap;  // UA5: the cap the tiers give the seats who saw the flop
  mw.no_flop_no_drop = no_flop_no_drop;
  mw.tree = cfg;
  json n;
  n["schema"] = "gs.spot/2";
  n["game"] = {{"variant", "nlhe"}, {"bb", bb}, {"sb", sb}, {"chip_unit", chip_unit}};
  if (limit != BetLimit::kNoLimit) n["game"]["limit"] = limit_name(limit);  // as check() (plo.md §2.1)
  n["game"]["ante"] = {{"mode", ante_mode}};
  if (ante_mode != "none") n["game"]["ante"]["amount"] = ante_amount;
  n["game"]["rake"] = {{"pct", rake_pct}, {"no_flop_no_drop", no_flop_no_drop}};
  if (rake_cap) n["game"]["rake"]["cap"] = *rake_cap;
  if (cap_tiers) n["game"]["rake"]["cap_tiers"] = cap_tiers->to_json();  // UA5
  n["seats"] = json::array();
  for (size_t i = 0; i < seats.size(); ++i) {
    const double committed = !any_committed ? pot / double(seats.size()) : seats[i].committed.value_or(0.0);
    mw.seat_id.push_back(seats[i].id);
    mw.ranges.push_back(ranges[i]);
    mw.stack.push_back(seats[i].stack);
    mw.committed.push_back(committed);
    n["seats"].push_back({{"id", seats[i].id}, {"stack", seats[i].stack}, {"committed", committed},
                          {"range", ranges[i].to_string()}});
  }
  std::string bstr;
  for (Card cd : board) bstr += card_string(cd);
  n["start"] = {{"street", kStreetNames[street]}, {"board", bstr}, {"pot", pot}};
  n["tree"] = tree_norm;
  res.normalized_json = canonical(n);
  res.spot_key = spot_key_of(mw, res.normalized_json).spot_key;
  res.mw = std::move(mw);
  return res;
}

MultiwaySpot compile_multiway(const std::string& json_text) {
  CheckResult r = check_multiway(json_text);
  if (const api::Diagnostic* e = r.first_error()) throw SpotError(e->pointer, e->message);
  return std::move(*r.mw);
}

}  // namespace gs::spot
