// gs.spot/1 parser, checker, normalizer and HU compiler (E4). Pointers: schemas/diagnostics.md;
// normalization: schemas/README.md §4; semantics: docs/design/spot_adapter.md.
#include "spot/spot.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

#include "gpusolver/action_tree.hpp"
#include "spot/json.hpp"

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
  std::string role;  // "" = not given
  double stack = 0;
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
  // A gs.spotdoc/1 holding the spot: pointers get the "/spot" prefix.
  const json* spotp = &root;
  if (const json* sch = member(root, "schema"); sch && sch->is_string() && *sch == "gs.spotdoc/1") {
    spotp = member(root, "spot");
    if (!spotp || !spotp->is_object()) {
      c.err("/spot", "a gs.spotdoc/1 needs a \"spot\" object");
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
        if (op && (!id || (id->is_string() && *id == kHuEngineId))) {
          try {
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
  if (const json* sch = member(s, "schema"); !sch || !sch->is_string() || *sch != "gs.spot/1") {
    c.err("/schema", "expected \"gs.spot/1\"");
    return res;
  }
  unknown_keys(c, s, "", {"schema", "game", "players", "start", "ranges", "tree"});

  // ---- game ----
  double bb = 1, ante = 0, chip_unit = 1, rake_pct = 0;
  std::optional<double> rake_cap;
  const json* game = member(s, "game");
  if (!game || !game->is_object()) {
    c.err("/game", "missing or not an object");
  } else {
    unknown_keys(c, *game, "/game", {"variant", "bb", "ante", "rake", "chip_unit"});
    const json* var = member(*game, "variant");
    if (!var || !var->is_string() || *var != "nlhe")
      c.err("/game/variant", "the HU engine supports \"nlhe\" only");
    if (!member(*game, "bb")) c.err("/game/bb", "missing");
    bb = number(c, *game, "bb", "/game/bb", 1, 0, true);
    ante = number(c, *game, "ante", "/game/ante", 0, 0, false);
    chip_unit = number(c, *game, "chip_unit", "/game/chip_unit", 1, 0, true);
    if (const json* rake = member(*game, "rake")) {
      if (!rake->is_object()) {
        c.err("/game/rake", "must be an object {pct, cap}");
      } else {
        unknown_keys(c, *rake, "/game/rake", {"pct", "cap"});
        rake_pct = number(c, *rake, "pct", "/game/rake/pct", 0, 0, false, 100);
        if (member(*rake, "cap")) rake_cap = number(c, *rake, "cap", "/game/rake/cap", 0, 0, false);
        if (rake_pct > 0 && rake_cap && *rake_cap == 0)
          c.warn("/game/rake/cap", "cap 0 means no rake (postflop-solver rule); use null for no cap");
      }
    }
  }

  // ---- players ----
  std::vector<SeatIn> seats;
  const json* players = member(s, "players");
  if (!players || !players->is_array()) {
    c.err("/players", "missing or not an array");
  } else {
    for (size_t i = 0; i < players->size(); ++i) {
      const json& p = (*players)[i];
      const std::string ptr = "/players/" + std::to_string(i);
      SeatIn seat;
      if (!p.is_object()) {
        c.err(ptr, "must be an object {id, role, stack}");
        seats.push_back(seat);
        continue;
      }
      unknown_keys(c, p, ptr, {"id", "role", "stack"});
      const json* id = member(p, "id");
      bool id_ok = id && id->is_string() && !id->get_ref<const std::string&>().empty() &&
                   id->get_ref<const std::string&>().size() <= 16 &&
                   std::isalpha(static_cast<unsigned char>((*id).get_ref<const std::string&>()[0]));
      if (id_ok)
        for (char ch : id->get_ref<const std::string&>())
          id_ok = id_ok && (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '+');
      if (!id_ok)
        c.err(ptr + "/id", "seat id must be 1-16 letters, digits, '_' or '+', starting with a letter");
      else
        seat.id = *id;
      if (const json* role = member(p, "role")) {
        if (!role->is_string() || (*role != "OOP" && *role != "IP"))
          c.err(ptr + "/role", "must be \"OOP\" or \"IP\"");
        else
          seat.role = *role;
      }
      if (!member(p, "stack")) c.err(ptr + "/stack", "missing");
      seat.stack = number(c, p, "stack", ptr + "/stack", 0, 0, true);
      seats.push_back(seat);
    }
    if (seats.size() != 2)
      c.err("/players",
            "the HU postflop engine needs exactly 2 players (got " + std::to_string(seats.size()) + ")");
    for (size_t i = 0; i < seats.size(); ++i)
      for (size_t k = 0; k < i; ++k)
        if (!seats[i].id.empty() && seats[i].id == seats[k].id)
          c.err("/players", "duplicate seat id \"" + seats[i].id + "\"");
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
  int oop = -1;  // index into seats
  std::map<std::string, double> committed;
  const json* start = member(s, "start");
  if (!start || !start->is_object()) {
    c.err("/start", "missing or not an object");
  } else {
    unknown_keys(c, *start, "/start", {"street", "board", "pot", "in_hand", "to_act", "committed"});
    const json* st = member(*start, "street");
    if (!st || !st->is_string()) {
      c.err("/start/street", "missing");
    } else if (*st == "preflop") {
      c.err("/start/street", "the HU postflop engine starts on the flop, turn or river");
    } else if ((street = street_of(*st)) < 0) {
      c.err("/start/street", "must be \"flop\", \"turn\" or \"river\"");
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
    if (hu) {
      int first_in_hand = -1;  // to_act default (schema): the first in_hand seat
      if (const json* ih = member(*start, "in_hand")) {
        std::set<std::string> in;
        if (!ih->is_array())
          c.err("/start/in_hand", "must be an array of seat ids");
        else
          for (const json& x : *ih) {
            if (!x.is_string() || seat_index(x) < 0)
              c.err("/start/in_hand", "unknown seat id " + x.dump());
            else {
              in.insert(x.get<std::string>());
              if (first_in_hand < 0) first_in_hand = seat_index(x);
            }
          }
        if (ih->is_array() && in.size() != seats.size())
          c.err("/start/in_hand", "the HU postflop engine needs both players in the hand");
      }
      int role_oop = -1, role_ip = -1;
      for (int i = 0; i < 2; ++i) {
        if (seats[i].role == "OOP") role_oop = role_oop < 0 ? i : 99;
        if (seats[i].role == "IP") role_ip = role_ip < 0 ? i : 99;
      }
      if (role_oop == 99 || role_ip == 99) {
        c.err("/players/1/role", "both players have the same role");
        role_oop = role_ip = -1;
      }
      if (const json* ta = member(*start, "to_act")) {
        if (!ta->is_string() || seat_index(*ta) < 0) {
          c.err("/start/to_act", "unknown seat id");
        } else {
          oop = seat_index(*ta);
          if (seats[oop].role == "IP")
            c.err("/start/to_act", "not the first seat to act postflop: its role is IP");
        }
      }
      if (oop < 0)
        oop = role_oop >= 0 ? role_oop : role_ip >= 0 ? 1 - role_ip : first_in_hand >= 0 ? first_in_hand : 0;
      if (const json* cm = member(*start, "committed")) {
        if (!cm->is_object()) {
          c.err("/start/committed", "must be an object {seat id: chips}");
        } else {
          double sum = 0;
          std::string last;
          for (auto it = cm->begin(); it != cm->end(); ++it) {
            const std::string ptr = "/start/committed/" + pointer_token(it.key());
            if (seat_index(it.key()) < 0) {
              c.err(ptr, "unknown seat id");
              continue;
            }
            if (!it->is_number() || !(it->get<double>() >= 0)) {
              c.err(ptr, "must be a number >= 0");
              continue;
            }
            committed[it.key()] = it->get<double>();
            sum += it->get<double>();
            last = ptr;
          }
          if (!last.empty() && pot > 0 && sum > pot * (1 + 1e-12))
            c.warn(last, "committed amounts sum to " + fmt(sum) + ", more than the pot " + fmt(pot));
          else if (!last.empty() && pot > 0 && sum < pot * (1 - 1e-12))
            c.info(last,
                   "dead money " + fmt(pot - sum) + " (pot " + fmt(pot) + " - committed " + fmt(sum) + ")");
        }
      }
    }
  }
  // Chip units and engine limits.
  double eff = 0;
  if (hu && seats[0].stack > 0 && seats[1].stack > 0) {
    eff = std::min(seats[0].stack, seats[1].stack);
    if (seats[0].stack != seats[1].stack) {
      const int big = seats[0].stack > seats[1].stack ? 0 : 1;
      c.warn("/players/" + std::to_string(big) + "/stack",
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

  // ---- ranges ----
  std::array<Range, 2> ranges;  // by seat index
  std::array<bool, 2> range_ok{false, false};
  const json* rg = member(s, "ranges");
  if (!rg || !rg->is_object()) {
    c.err("/ranges", "missing or not an object");
  } else if (hu) {
    for (auto it = rg->begin(); it != rg->end(); ++it)
      if (seat_index(it.key()) < 0) c.err("/ranges/" + pointer_token(it.key()), "unknown seat id");
    for (int i = 0; i < 2; ++i) {
      const std::string ptr = "/ranges/" + pointer_token(seats[i].id);
      const json* r = member(*rg, seats[i].id.c_str());
      if (!r || !r->is_string()) {
        c.err(ptr, "missing range for seat " + seats[i].id);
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
            unknown_keys(c, e, ep, {"seat", "bet", "raise", "add_allin", "dont_3bet"});
            const json* seat = member(e, "seat");
            int si = seat && seat->is_string() ? seat_index(*seat) : -1;
            if (si < 0) {
              c.err(ep + "/seat", "unknown seat id");
            } else if (!seen.insert(seat->get<std::string>()).second) {
              c.err(ep + "/seat", "seat listed twice on the " + std::string(kStreetNames[st]));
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
      if (const json* cm = member(t, "cap_mode")) {
        if (!cm->is_string() || (*cm != "nl" && *cm != "limit"))
          c.err("/tree/cap_mode", "must be \"nl\" or \"limit\"");
        else
          cap_nl = *cm == "nl";
      }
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
        if (!ed->is_array())
          c.err("/tree/edits", "must be an array");
        else if (!ed->empty())
          c.warn("/tree/edits", "tree edits are v0.2 (E8): ignored");
      }
    }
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
  hs.ranges = {ranges[oop], ranges[ip]};
  for (int p = 0; p < 2; ++p) hs.hands[p] = private_hands(hs.ranges[p], mask_of(board));
  hs.chip_unit = chip_unit;
  hs.bb = bb;
  hs.pot = pot;
  hs.effective_stack = eff;
  hs.rake_pct = rake_pct;
  for (int p = 0; p < 2; ++p) {
    const std::string& id = seats[seat_of[p]].id;
    hs.start_committed[p] = committed.empty() ? pot / 2 : (committed.count(id) ? committed.at(id) : 0.0);
  }
  hs.rake_cap = rake_cap;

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
    // Rake (E15, docs/design/rake.md): gs.spot/1 pct -> rate, cap in display chips -> engine chips, null = none.
    tc.rake_rate = rake_pct / 100;
    tc.rake_cap = rake_cap ? *rake_cap / chip_unit : std::numeric_limits<double>::infinity();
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
    if (c.errors == 0) {
      // Validates and runs the builder's checks (kMaxActions, forced actions) without storing the tree, and
      // gives up past kMaxTemplateNodes so that a pathological size grid costs milliseconds, not gigabytes.
      const TreeCount cnt = count_tree_nodes(tc, kMaxTemplateNodes);
      if (cnt.exceeded) {
        res.tree_too_large = true;
        c.err("/tree", "tree too large: more than " + std::to_string(kMaxTemplateNodes) +
                           " betting nodes (use fewer sizes, a raise cap or larger merging)");
      } else {
        res.template_nodes = cnt.nodes;
      }
    }
  } catch (const std::invalid_argument& e) {
    c.err("/tree", e.what());
  }
  if (c.errors > 0) return res;

  // ---- normalized form (schemas/README.md §4) ----
  json n;
  n["schema"] = "gs.spot/1";
  n["game"] = {{"variant", "nlhe"}, {"bb", bb}, {"ante", ante}, {"chip_unit", chip_unit}};
  n["game"]["rake"] = {{"pct", rake_pct}};
  if (rake_cap) n["game"]["rake"]["cap"] = *rake_cap;
  n["players"] = json::array();
  for (int i = 0; i < 2; ++i)
    n["players"].push_back(
        {{"id", seats[i].id}, {"role", i == oop ? "OOP" : "IP"}, {"stack", seats[i].stack}});
  std::string bstr;
  for (Card cd : board) bstr += card_string(cd);
  n["start"] = {{"street", kStreetNames[street]},
                {"board", bstr},
                {"pot", pot},
                {"in_hand", json::array({seats[0].id, seats[1].id})},
                {"to_act", seats[oop].id}};
  json cm = json::object();
  for (int i = 0; i < 2; ++i)
    cm[seats[i].id] =
        committed.empty() ? pot / 2 : (committed.count(seats[i].id) ? committed[seats[i].id] : 0.0);
  n["start"]["committed"] = cm;
  n["ranges"] = {{seats[0].id, ranges[0].to_string()}, {seats[1].id, ranges[1].to_string()}};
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
  t["cap_mode"] = cap_nl ? "nl" : "limit";
  t["dont_3bet"] = all_d3;
  t["force_flop"] = street == 0 ? force_flop : "none";
  if (min_bet) t["min_bet"] = *min_bet;
  if (after_raise)
    t["one_size_after_raise"] = {{"bet", engine_text(after_raise->first)},
                                 {"raise", engine_text(after_raise->second)}};
  t["edits"] = json::array();
  n["tree"] = t;
  res.normalized_json = canonical(n);
  res.spot_key = spot_key_v1(res.normalized_json);
  res.hu = std::move(hs);
  return res;
}

HuSpot compile(const std::string& json_text) {
  CheckResult r = check(json_text);
  if (const api::Diagnostic* e = r.first_error()) throw SpotError(e->pointer, e->message);
  return std::move(*r.hu);
}

}  // namespace gs::spot
