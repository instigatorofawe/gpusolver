// gs.spot/2 rule layer: positions, sizes, validation and the JSON front end (MC3; docs/design/spot_v2.md
// §3-5, §8). The semantics live in rule_compiler.cpp; this file only reads and checks the spot.
#include "gpusolver/mccfr/rules.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>

namespace gs::mccfr::rules {

namespace {

using nlohmann::json;

const char* const kCanonicalPositions[] = {"SB", "BB",  "BTN",   "CO",    "HJ",
                                           "LJ", "UTG", "UTG+1", "UTG+2", "UTG+3"};

bool is_canonical_position(const std::string& s) {
  return std::find(std::begin(kCanonicalPositions), std::end(kCanonicalPositions), s) !=
         std::end(kCanonicalPositions);
}

// A positive decimal number as the schema writes it: [1-9][0-9]*(\.[0-9]+)? or 0\.[0-9]*[1-9][0-9]*.
// Returns the number of characters consumed (0 = no match) and the value.
size_t scan_positive(std::string_view s, double& v) {
  size_t i = 0;
  if (i < s.size() && s[i] >= '1' && s[i] <= '9') {
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    if (i < s.size() && s[i] == '.') {
      size_t j = i + 1;
      while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
      if (j == i + 1) return 0;
      i = j;
    }
  } else if (s.size() >= 2 && s[0] == '0' && s[1] == '.') {
    size_t j = 2;
    bool nonzero = false;
    while (j < s.size() && s[j] >= '0' && s[j] <= '9') nonzero |= s[j++] != '0';
    if (!nonzero) return 0;
    i = j;
  } else {
    return 0;
  }
  const auto r = std::from_chars(s.data(), s.data() + i, v);  // locale-independent
  if (r.ec != std::errc() || r.ptr != s.data() + i || !(v > 0) || !std::isfinite(v)) return 0;
  return i;
}

// The schema's seat id: ^[A-Za-z][A-Za-z0-9_+]{0,15}$ (no ':' or '/': C4 paths prefix steps with it).
bool valid_seat_id(std::string_view id) {
  const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
  if (id.empty() || id.size() > 16 || !letter(id[0])) return false;
  return std::all_of(id.begin() + 1, id.end(),
                     [&](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_' || c == '+'; });
}

std::string shortest(double v) {
  char buf[64];
  const auto r = std::to_chars(buf, buf + sizeof buf, v);
  return std::string(buf, r.ptr);
}

void add(Diagnostics& d, int32_t sev, std::string pointer, std::string message) {
  d.push_back({sev, std::move(pointer), std::move(message)});
}

// An integral JSON number (JSON Schema "integer": 100 and 100.0 alike).
bool as_integer(const json& j, int64_t& out) {
  if (j.is_number_integer()) {
    out = j.get<int64_t>();
    return true;
  }
  if (j.is_number_float()) {
    const double v = j.get<double>();
    if (std::isfinite(v) && v == std::floor(v) && std::fabs(v) < 9.0e15) {
      out = int64_t(v);
      return true;
    }
  }
  return false;
}

// obj[key] is the string v. Never throws (nlohmann's value(key, "") throws when the key holds another type).
bool is_str(const json& obj, const char* key, std::string_view v) {
  if (!obj.is_object()) return false;
  const auto it = obj.find(key);
  return it != obj.end() && it->is_string() && it->get_ref<const std::string&>() == v;
}

struct Reader {
  Diagnostics& d;

  bool integer(const json& obj, const char* key, const std::string& ptr, int64_t& out, int64_t lo,
               int64_t hi) {
    if (!obj.contains(key)) return false;
    int64_t v = 0;
    if (!as_integer(obj[key], v) || v < lo || v > hi) {
      add(d, Diagnostic::kError, ptr + "/" + key,
          std::string(key) + " must be an integer from " + std::to_string(lo) + " to " + std::to_string(hi));
      return false;
    }
    out = v;
    return true;
  }
  void integer(const json& obj, const char* key, const std::string& ptr, int& out, int lo, int hi) {
    int64_t v = 0;
    if (integer(obj, key, ptr, v, lo, hi)) out = int(v);
  }
  void number(const json& obj, const char* key, const std::string& ptr, double& out) {
    if (!obj.contains(key)) return;
    if (!obj[key].is_number() || !(obj[key].get<double>() >= 0)) {
      add(d, Diagnostic::kError, ptr + "/" + key, std::string(key) + " must be a number >= 0");
      return;
    }
    out = obj[key].get<double>();
  }
  // A non-empty array of strings; a single string too where the schema allows one (`facing` only).
  bool strings(const json& j, const std::string& ptr, std::vector<std::string>& out, bool single_ok = false) {
    if (single_ok && j.is_string()) {
      out.push_back(j.get<std::string>());
      return true;
    }
    if (j.is_array() && !j.empty()) {
      for (size_t i = 0; i < j.size(); ++i) {
        if (!j[i].is_string()) {
          add(d, Diagnostic::kError, ptr + "/" + std::to_string(i), "expected a string");
          return false;
        }
        out.push_back(j[i].get<std::string>());
      }
      return true;
    }
    add(d, Diagnostic::kError, ptr,
        single_ok ? "expected a string or a non-empty list of strings"
                  : "expected a non-empty list of strings");
    return false;
  }
};

void parse_when(const json& w, const std::string& ptr, When& out, Reader& rd) {
  if (!w.is_object()) {
    add(rd.d, Diagnostic::kError, ptr, "`when` must be an object");
    return;
  }
  static const char* const kKeys[] = {
      "level",       "level_gte",       "level_lte",        "facing",           "position",
      "seat",        "ip_vs_aggressor", "in_pot_after_gte", "in_pot_after_lte", "limpers_gte",
      "callers_gte", "eff_bb_lte",      "eff_bb_gte",       "aggressor_position", "opener_position"};
  for (const auto& [k, v] : w.items())
    if (std::find_if(std::begin(kKeys), std::end(kKeys), [&](const char* x) { return k == x; }) ==
        std::end(kKeys))
      add(rd.d, Diagnostic::kError, ptr + "/" + k, "unknown predicate `" + k + "`");
  rd.integer(w, "level", ptr, out.level, 0, 10);
  rd.integer(w, "level_gte", ptr, out.level_gte, 0, 10);
  rd.integer(w, "level_lte", ptr, out.level_lte, 0, 10);
  rd.integer(w, "in_pot_after_gte", ptr, out.in_pot_after_gte, 1, kMaxSeats);
  rd.integer(w, "in_pot_after_lte", ptr, out.in_pot_after_lte, 1, kMaxSeats);
  rd.integer(w, "limpers_gte", ptr, out.limpers_gte, 0, 10);
  rd.integer(w, "callers_gte", ptr, out.callers_gte, 0, 10);
  rd.number(w, "eff_bb_lte", ptr, out.eff_bb_lte);
  rd.number(w, "eff_bb_gte", ptr, out.eff_bb_gte);
  if (w.contains("facing")) {
    std::vector<std::string> f;
    if (rd.strings(w["facing"], ptr + "/facing", f, /*single_ok=*/true))
      for (size_t i = 0; i < f.size(); ++i) {
        int bit = -1;
        for (int k = 0; k < 4; ++k)
          if (f[i] == facing_name(Facing(k))) bit = k;
        if (bit < 0)
          add(rd.d, Diagnostic::kError,
              ptr + "/facing" + (w["facing"].is_array() ? "/" + std::to_string(i) : ""),
              "unknown facing `" + f[i] + "` (unopened, limp, raise, allin)");
        else
          out.facing |= uint8_t(1u << bit);
      }
  }
  if (w.contains("position") && rd.strings(w["position"], ptr + "/position", out.position))
    for (size_t i = 0; i < out.position.size(); ++i)
      if (!is_canonical_position(out.position[i]))
        add(rd.d, Diagnostic::kError, ptr + "/position/" + std::to_string(i),
            "unknown position `" + out.position[i] + "` (spot_v2.md §3)");
  // MC21a: the positions of the last aggressor and of the opener (docs/design/mc21.md §3.3).
  for (const char* key : {"aggressor_position", "opener_position"}) {
    std::vector<std::string>& v = std::string_view(key) == "aggressor_position" ? out.aggressor_position
                                                                                : out.opener_position;
    if (w.contains(key) && rd.strings(w[key], ptr + "/" + key, v))
      for (size_t i = 0; i < v.size(); ++i)
        if (!is_canonical_position(v[i]))
          add(rd.d, Diagnostic::kError, ptr + "/" + key + "/" + std::to_string(i),
              "unknown position `" + v[i] + "` (spot_v2.md §3)");
  }
  if (w.contains("seat")) rd.strings(w["seat"], ptr + "/seat", out.seat);
  if (w.contains("ip_vs_aggressor")) {
    if (!w["ip_vs_aggressor"].is_boolean())
      add(rd.d, Diagnostic::kError, ptr + "/ip_vs_aggressor", "ip_vs_aggressor must be true or false");
    else
      out.ip_vs_aggressor = w["ip_vs_aggressor"].get<bool>() ? 1 : 0;
  }
}

// One `allow` token: its AllowBit, 0 if unknown. "max" (PL3r) is the largest legal raise, the same action as
// "allin" (pl3r.md §3.1).
uint8_t allow_bit(const std::string& a) {
  return a == "fold"                  ? kAllowFold
         : a == "check"               ? kAllowCheck
         : a == "call"                ? kAllowCall
         : a == "raise"               ? kAllowRaise
         : a == "allin" || a == "max" ? kAllowAllIn
                                      : 0;
}

void parse_preflop_rule(const json& r, const std::string& ptr, PreflopRule& out, Reader& rd, Limit limit) {
  if (!r.is_object()) {
    add(rd.d, Diagnostic::kError, ptr, "a preflop rule must be an object");
    return;
  }
  for (const auto& [k, v] : r.items())
    if (k != "when" && k != "allow" && k != "raise" && k != "note")
      add(rd.d, Diagnostic::kError, ptr + "/" + k, "unknown rule member `" + k + "`");
  if (r.contains("when")) parse_when(r["when"], ptr + "/when", out.when, rd);
  if (!r.contains("allow")) {
    add(rd.d, Diagnostic::kError, ptr + "/allow", "a rule needs `allow`");
  } else {
    std::vector<std::string> allow;
    if (rd.strings(r["allow"], ptr + "/allow", allow))
      for (size_t i = 0; i < allow.size(); ++i) {
        const std::string& a = allow[i];
        const uint8_t bit = allow_bit(a);
        if (!bit)
          add(rd.d, Diagnostic::kError, ptr + "/allow/" + std::to_string(i),
              "unknown action `" + a + "` (fold, check, call, raise, allin, max)");
        else if (a == "allin" && limit == Limit::kPotLimit)
          add(rd.d, Diagnostic::kInfo, ptr + "/allow/" + std::to_string(i),
              "under pot-limit \"allin\" plays as the pot-limit maximum (an all-in only where the stack is at "
              "most that maximum); \"max\" says the same");
        out.allow |= bit;
      }
  }
  if (r.contains("raise")) {
    const json& z = r["raise"];
    if (!z.is_array()) {
      add(rd.d, Diagnostic::kError, ptr + "/raise", "`raise` must be a list of sizes");
      return;
    }
    for (size_t i = 0; i < z.size(); ++i) {
      RaiseSize s;
      if (!z[i].is_string() || !parse_raise_size(z[i].get<std::string>(), s))
        add(rd.d, Diagnostic::kError, ptr + "/raise/" + std::to_string(i),
            "bad size " + z[i].dump() + " (Nbb, Nx or Nc with N > 0, optionally +Mbb/caller)");
      else
        out.raise.push_back(s);
    }
  }
}

// MC21a: one tree.edits entry (spot_v2.md §5.9). Structural errors only; what an edit does to the tree (stale
// selectors, refused actions) is the compiler's (rule_compiler.cpp).
void parse_edit(const json& e, const std::string& ptr, PreflopEdit& out, Reader& rd) {
  if (!e.is_object()) {
    add(rd.d, Diagnostic::kError, ptr, "an edit must be an object");
    return;
  }
  const std::string op = e.contains("op") && e["op"].is_string() ? e["op"].get<std::string>() : "";
  if (op == "set_menu")
    out.op = PreflopEdit::Op::kSetMenu;
  else if (op == "add_size")
    out.op = PreflopEdit::Op::kAddSize;
  else if (op == "remove_action")
    out.op = PreflopEdit::Op::kRemoveAction;
  else {
    add(rd.d, Diagnostic::kError, ptr + "/op", "an edit needs `op`: set_menu, add_size or remove_action");
    return;
  }
  for (const auto& [k, v] : e.items()) {
    const bool common = k == "op" || k == "at" || k == "when" || k == "note" || k == "hint";
    const bool own = out.op == PreflopEdit::Op::kSetMenu  ? (k == "allow" || k == "raise")
                     : out.op == PreflopEdit::Op::kAddSize ? k == "size"
                                                           : k == "action";
    if (!common && !own) add(rd.d, Diagnostic::kError, ptr + "/" + k, "`" + k + "` is not a member of " + op);
  }
  for (const char* k : {"note", "hint"})
    if (e.contains(k) && !e[k].is_string())
      add(rd.d, Diagnostic::kError, ptr + "/" + k, std::string("`") + k + "` must be a string");
  if (e.contains("note") && e["note"].is_string()) out.note = e["note"].get<std::string>();
  if (e.contains("hint") && e["hint"].is_string()) out.hint = e["hint"].get<std::string>();
  if (e.contains("at")) {
    out.has_at = true;
    if (!e["at"].is_string() || !parse_selector(e["at"].get<std::string>(), out.at))
      add(rd.d, Diagnostic::kError, ptr + "/at",
          "bad selector " + e["at"].dump() +
              ": \"-\" or steps [seat:]F, X, C, A, R, R<k>of<n> (or a C4 path) joined by \"/\"");
  }
  if (e.contains("when")) {
    out.has_when = true;
    parse_when(e["when"], ptr + "/when", out.when, rd);
  }
  if (!out.has_at && !out.has_when)
    add(rd.d, Diagnostic::kError, ptr, "an edit needs a target: `at` (one node), `when` (a pattern) or both");
  switch (out.op) {
    case PreflopEdit::Op::kSetMenu:
      if (!e.contains("allow") && !e.contains("raise"))
        add(rd.d, Diagnostic::kError, ptr, "set_menu needs `allow`, `raise` or both");
      if (e.contains("allow")) {
        out.has_allow = true;
        std::vector<std::string> allow;
        if (rd.strings(e["allow"], ptr + "/allow", allow))
          for (size_t i = 0; i < allow.size(); ++i) {
            const uint8_t bit = allow_bit(allow[i]);
            if (!bit)
              add(rd.d, Diagnostic::kError, ptr + "/allow/" + std::to_string(i),
                  "unknown action `" + allow[i] + "` (fold, check, call, raise, allin, max)");
            out.allow |= bit;
            out.allow_tokens.push_back(bit);
          }
      }
      if (e.contains("raise")) {
        out.has_raise = true;
        const json& z = e["raise"];
        if (!z.is_array()) {
          add(rd.d, Diagnostic::kError, ptr + "/raise", "`raise` must be a list of sizes");
        } else {
          if (z.size() > size_t(kMaxRaiseSizes))
            add(rd.d, Diagnostic::kError, ptr + "/raise", "at most 8 raise sizes");
          for (size_t i = 0; i < z.size(); ++i) {
            RaiseSize rs;
            if (!z[i].is_string() || !parse_raise_size(z[i].get<std::string>(), rs))
              add(rd.d, Diagnostic::kError, ptr + "/raise/" + std::to_string(i),
                  "bad size " + z[i].dump() + " (Nbb, Nx or Nc with N > 0, optionally +Mbb/caller)");
            else
              out.raise.push_back(rs);
          }
        }
      }
      break;
    case PreflopEdit::Op::kAddSize:
      if (!e.contains("size") || !e["size"].is_string() || !parse_raise_size(e["size"].get<std::string>(), out.size))
        add(rd.d, Diagnostic::kError, ptr + "/size",
            "add_size needs a `size` (Nbb, Nx or Nc with N > 0, optionally +Mbb/caller)");
      break;
    case PreflopEdit::Op::kRemoveAction:
      if (!e.contains("action") || !e["action"].is_string() ||
          !parse_sel_step(e["action"].get<std::string>(), out.action, /*seat_ok=*/false))
        add(rd.d, Diagnostic::kError, ptr + "/action",
            "remove_action needs an `action`: F, X, C, A, R or R<k>of<n> (no seat)");
      else if (out.has_when && out.action.kind == SelStep::kRaise)
        add(rd.d, Diagnostic::kError, ptr + "/action",
            "a pattern edit removes kinds only (F, X, C, A); to remove its sized raises use set_menu with "
            "\"raise\": []");
      break;
  }
}

void parse_postflop_rule(const json& r, const std::string& ptr, PostflopRule& out, Reader& rd) {
  if (!r.is_object()) {
    add(rd.d, Diagnostic::kError, ptr, "a postflop entry must be an object");
    return;
  }
  if (r.contains("when")) {
    const json& w = r["when"];
    if (!w.is_object()) {
      add(rd.d, Diagnostic::kError, ptr + "/when", "`when` must be an object");
    } else {
      for (const auto& [k, v] : w.items())
        if (k != "pot_type" && k != "players")
          add(rd.d, Diagnostic::kError, ptr + "/when/" + k, "unknown predicate `" + k + "`");
      if (w.contains("pot_type")) {
        std::vector<std::string> t;
        if (rd.strings(w["pot_type"], ptr + "/when/pot_type", t))
          for (size_t i = 0; i < t.size(); ++i) {
            int bit = -1;
            for (int k = 0; k < kPotTypes; ++k)
              if (t[i] == pot_type_name(PotType(k))) bit = k;
            if (bit < 0)
              add(rd.d, Diagnostic::kError, ptr + "/when/pot_type/" + std::to_string(i),
                  "unknown pot type `" + t[i] + "` (limped, srp, 3bp, 4bp, 5bp+)");
            else
              out.pot_types |= uint8_t(1u << bit);
          }
      }
      rd.integer(w, "players", ptr + "/when", out.players, 2, kMaxSeats);
    }
  }
  // The sizes tree is the postflop engine's (MC10); one rule-layer check: rules.postflop trees serve many
  // seat pairs, so their entries name roles, never seats (spot_v2.md §8).
  if (!r.contains("tree") || !r["tree"].is_object()) {
    add(rd.d, Diagnostic::kError, ptr + "/tree", "a postflop entry needs a sizes `tree`");
    return;
  }
  const json& t = r["tree"];
  if (t.contains("sizes") && t["sizes"].is_object())
    for (const auto& [street, list] : t["sizes"].items())
      if (list.is_array())
        for (size_t i = 0; i < list.size(); ++i)
          if (list[i].is_object() && list[i].contains("seat"))
            add(rd.d, Diagnostic::kError, ptr + "/tree/sizes/" + street + "/" + std::to_string(i) + "/seat",
                "rules.postflop trees address seats by `role` (OOP / IP), never by `seat`");
}

// tree.leaf_model (MC8): {"kind": "equity"} or {"kind": "eqr", "params": {"heads_up": {"<pot type>": [OOP, IP]},
// "three_way": {"<pot type>": [OOP, MID, IP]}}}; every entry optional (absent = the default table's).
void parse_leaf_model(const json& m, const std::string& ptr, LeafModel& out, Reader& rd) {
  if (!m.is_object()) {
    add(rd.d, Diagnostic::kError, ptr, "leaf_model must be an object {kind, params}");
    return;
  }
  for (const auto& [k, v] : m.items())
    if (k != "kind" && k != "params") add(rd.d, Diagnostic::kError, ptr + "/" + k, "unknown member `" + k + "`");
  const std::string kind = m.contains("kind") && m["kind"].is_string() ? m["kind"].get<std::string>() : "";
  if (kind == "equity") out.kind = LeafKind::kEquity;
  else if (kind == "eqr") out.kind = LeafKind::kEqr;
  else {
    add(rd.d, Diagnostic::kError, ptr + "/kind", "leaf_model.kind must be \"equity\" or \"eqr\"");
    return;
  }
  if (!m.contains("params")) return;
  const json& p = m["params"];
  const std::string pp = ptr + "/params";
  if (!p.is_object()) {
    add(rd.d, Diagnostic::kError, pp, "params must be an object");
    return;
  }
  if (out.kind == LeafKind::kEquity) {
    if (!p.empty()) add(rd.d, Diagnostic::kError, pp, "the equity leaf has no parameters");
    return;
  }
  for (const auto& [k, v] : p.items())
    if (k != "heads_up" && k != "three_way")
      add(rd.d, Diagnostic::kError, pp + "/" + k, "unknown member `" + k + "` (heads_up, three_way)");
  auto table = [&](const char* key, size_t width, auto& rows) {
    if (!p.contains(key)) return;
    const json& t = p[key];
    const std::string tp = pp + "/" + key;
    if (!t.is_object()) {
      add(rd.d, Diagnostic::kError, tp, std::string(key) + " must be an object of pot types");
      return;
    }
    for (const auto& [name, f] : t.items()) {
      int type = -1;
      for (int k = 0; k < kPotTypes; ++k)
        if (name == pot_type_name(PotType(k))) type = k;
      if (type < 0) {
        add(rd.d, Diagnostic::kError, tp + "/" + name, "unknown pot type `" + name + "` (limped, srp, 3bp, 4bp, 5bp+)");
        continue;
      }
      bool ok = f.is_array() && f.size() == width;
      for (size_t i = 0; ok && i < width; ++i)
        ok = f[i].is_number() && f[i].get<double>() > 0 && f[i].get<double>() <= 10 && std::isfinite(f[i].get<double>());
      if (!ok) {
        add(rd.d, Diagnostic::kError, tp + "/" + name,
            "expected " + std::to_string(width) + " factors in (0, 10], first to act first (" +
                (width == 2 ? std::string("OOP, IP") : std::string("OOP, MID, IP")) + ")");
        continue;
      }
      for (size_t i = 0; i < width; ++i) rows[size_t(type)][i] = f[i].get<double>();
    }
  };
  table("heads_up", 2, out.eqr.heads_up);
  table("three_way", 3, out.eqr.three_way);
}

}  // namespace

const char* limit_text(Limit l) { return l == Limit::kPotLimit ? "pl" : "nl"; }

int variant_hole_cards(std::string_view v) {
  return v == "nlhe" ? 2 : v == "plo4" ? 4 : v == "plo5" ? 5 : v == "plo6" ? 6 : 0;
}

bool has_error(const Diagnostics& d) {
  return std::any_of(d.begin(), d.end(),
                     [](const Diagnostic& x) { return x.severity >= Diagnostic::kError; });
}

std::vector<std::string> position_names(int n) {
  if (n < kMinSeats || n > kMaxSeats) return {};
  if (n == 2) return {"BB", "SB"};
  const int m = n - 2;  // non-blind seats
  std::vector<std::string> out{"SB", "BB"};
  const std::vector<std::string> tail{"HJ", "CO", "BTN"};
  if (m <= 3) {
    out.insert(out.end(), tail.end() - m, tail.end());
  } else {
    out.push_back("UTG");
    for (int i = 1; i < m - 4; ++i) out.push_back("UTG+" + std::to_string(i));
    if (m >= 5) out.push_back("LJ");
    out.insert(out.end(), tail.begin(), tail.end());
  }
  return out;
}

const char* facing_name(Facing f) {
  switch (f) {
    case Facing::kUnopened:
      return "unopened";
    case Facing::kLimp:
      return "limp";
    case Facing::kRaise:
      return "raise";
    case Facing::kAllIn:
      return "allin";
  }
  return "?";
}

const char* capped_raises_name(CappedRaises c) { return c == CappedRaises::kRules ? "rules" : "allin"; }

const char* pot_type_name(PotType t) {
  switch (t) {
    case PotType::kLimped:
      return "limped";
    case PotType::kSrp:
      return "srp";
    case PotType::k3bp:
      return "3bp";
    case PotType::k4bp:
      return "4bp";
    case PotType::k5bpPlus:
      return "5bp+";
  }
  return "?";
}

bool parse_raise_size(std::string_view s, RaiseSize& out) {
  RaiseSize r;
  size_t i = scan_positive(s, r.value);
  if (!i) return false;
  std::string_view rest = s.substr(i);
  if (rest.substr(0, 2) == "bb") {
    r.unit = RaiseSize::Unit::kBb;
    rest.remove_prefix(2);
  } else if (!rest.empty() && rest[0] == 'x') {
    r.unit = RaiseSize::Unit::kTimes;
    rest.remove_prefix(1);
  } else if (!rest.empty() && rest[0] == 'c') {
    r.unit = RaiseSize::Unit::kChips;
    rest.remove_prefix(1);
  } else {
    return false;
  }
  if (!rest.empty()) {
    if (rest[0] != '+') return false;
    rest.remove_prefix(1);
    const size_t j = scan_positive(rest, r.per_caller_bb);
    if (!j || rest.substr(j) != "bb/caller") return false;
  }
  out = r;
  return true;
}

std::string raise_size_text(const RaiseSize& s) {
  std::string t = shortest(s.value);
  t += s.unit == RaiseSize::Unit::kBb ? "bb" : s.unit == RaiseSize::Unit::kTimes ? "x" : "c";
  if (s.per_caller_bb > 0) t += "+" + shortest(s.per_caller_bb) + "bb/caller";
  return t;
}

bool When::always() const {
  return level < 0 && level_gte < 0 && level_lte < 0 && facing == 0 && position.empty() && seat.empty() &&
         ip_vs_aggressor < 0 && in_pot_after_gte < 0 && in_pot_after_lte < 0 && limpers_gte < 0 &&
         callers_gte < 0 && eff_bb_lte < 0 && eff_bb_gte < 0 && aggressor_position.empty() &&
         opener_position.empty();
}

const char* edit_op_name(PreflopEdit::Op op) {
  return op == PreflopEdit::Op::kSetMenu ? "set_menu" : op == PreflopEdit::Op::kAddSize ? "add_size" : "remove_action";
}

std::string SelStep::text() const {
  std::string t = seat.empty() ? "" : seat + ":";
  static const char kLetter[] = {'F', 'X', 'C', 'R', 'A'};
  t += kLetter[kind];
  if (chips >= 0) return t + std::to_string(chips);
  if (kind == kRaise && count > 1) t += std::to_string(rank) + "of" + std::to_string(count);
  return t;
}

bool parse_sel_step(std::string_view text, SelStep& out, bool seat_ok) {
  SelStep st;
  std::string_view tok = text;
  if (const size_t c = text.find(':'); c != std::string_view::npos) {
    if (!seat_ok || !valid_seat_id(text.substr(0, c))) return false;
    st.seat = std::string(text.substr(0, c));
    tok = text.substr(c + 1);
  }
  if (tok.empty()) return false;
  const char k = tok[0];
  const std::string_view rest = tok.substr(1);
  switch (k) {
    case 'F': st.kind = SelStep::kFold; break;
    case 'X': st.kind = SelStep::kCheck; break;
    case 'C': st.kind = SelStep::kCall; break;
    case 'R': st.kind = SelStep::kRaise; break;
    case 'A': st.kind = SelStep::kAllIn; break;
    default: return false;
  }
  if (rest.empty()) {
    if (st.kind == SelStep::kRaise) st.rank = st.count = 1;
    out = std::move(st);
    return true;
  }
  if (st.kind != SelStep::kRaise && st.kind != SelStep::kAllIn) return false;
  // R<k>of<n>: k = 1..n, n = 2..9 (one digit each: 8 sizes and, under pot-limit, the maximum).
  if (st.kind == SelStep::kRaise && rest.size() == 4 && rest.substr(1, 2) == "of" && rest[0] >= '1' &&
      rest[0] <= '9' && rest[3] >= '2' && rest[3] <= '9') {
    st.rank = uint8_t(rest[0] - '0');
    st.count = uint8_t(rest[3] - '0');
    if (st.rank > st.count) return false;
    out = std::move(st);
    return true;
  }
  // A C4 chip step: 0 or [1-9][0-9]{0,14} (input only).
  if (!seat_ok) return false;
  if (rest.size() > 15 || (rest.size() > 1 && rest[0] == '0')) return false;
  int64_t v = 0;
  for (char c : rest) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  st.chips = v;
  out = std::move(st);
  return true;
}

bool parse_selector(std::string_view text, std::vector<SelStep>& out) {
  out.clear();
  if (text == "-") return true;
  size_t b = 0;
  for (;;) {
    const size_t e = text.find('/', b);
    SelStep st;
    if (!parse_sel_step(text.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b), st)) {
      out.clear();
      return false;
    }
    out.push_back(std::move(st));
    if (e == std::string_view::npos) return true;
    b = e + 1;
  }
}

std::string selector_text(const std::vector<SelStep>& steps) {
  if (steps.empty()) return "-";
  std::string t;
  for (const SelStep& st : steps) t += (t.empty() ? "" : "/") + st.text();
  return t;
}

Diagnostics validate(const RulesSpot& sp) {
  Diagnostics d;
  const int n = sp.seats();
  if (n < kMinSeats || n > kMaxSeats)
    add(d, Diagnostic::kError, "/seats",
        "the rule layer needs 2 to 10 seats (got " + std::to_string(n) + ")");
  // The variant (plo.md §2.1, §2.3): a known name, and no more seats than one deck deals (PLO5 9, PLO6 7).
  const int hole = variant_hole_cards(sp.variant);
  if (hole == 0)
    add(d, Diagnostic::kError, "/game/variant",
        "unknown variant `" + sp.variant + "` (nlhe, plo4, plo5, plo6)");
  else if (n > deck_seat_limit(hole) && n <= kMaxSeats)
    add(d, Diagnostic::kError, "/seats",
        sp.variant + " deals at most " + std::to_string(deck_seat_limit(hole)) + " players from one deck (got " +
            std::to_string(n) + ")");
  if (sp.ids.size() != sp.stacks.size()) add(d, Diagnostic::kError, "/seats", "one id per seat");
  for (size_t i = 0; i < sp.ids.size(); ++i) {
    if (!valid_seat_id(sp.ids[i]))
      add(d, Diagnostic::kError, "/seats/" + std::to_string(i) + "/id",
          "seat id `" + sp.ids[i] +
              "`: a letter, then at most 15 letters, digits, _ or + (node paths use it)");
    for (size_t j = 0; j < i; ++j)
      if (sp.ids[i] == sp.ids[j])
        add(d, Diagnostic::kError, "/seats/" + std::to_string(i) + "/id",
            "duplicate seat id `" + sp.ids[i] + "`");
  }
  // Chips: integers, and every amount a node can carry (a commitment, the pot) fits gs.sol/2's i32.
  int64_t total = 0;
  for (size_t i = 0; i < sp.stacks.size(); ++i) {
    if (sp.stacks[i] <= 0)
      add(d, Diagnostic::kError, "/seats/" + std::to_string(i) + "/stack", "a stack must be positive");
    total += std::max<int64_t>(sp.stacks[i], 0);
  }
  if (total > std::numeric_limits<int32_t>::max())
    add(d, Diagnostic::kError, "/seats", "the chips of all seats must fit 32 bits (gs.sol/2 tree/v2)");
  if (sp.chip_unit < 1) add(d, Diagnostic::kError, "/game/chip_unit", "chip_unit must be a positive integer");
  if (sp.bb <= 0) add(d, Diagnostic::kError, "/game/bb", "bb must be positive");
  if (sp.sb < 0) add(d, Diagnostic::kError, "/game/sb", "sb must not be negative");
  if (sp.sb > sp.bb) add(d, Diagnostic::kError, "/game/sb", "sb > bb");
  if (sp.ante < 0) add(d, Diagnostic::kError, "/game/ante/amount", "the ante must not be negative");
  if (sp.max_postflop_players < 2 || sp.max_postflop_players > kMaxSeats)
    add(d, Diagnostic::kError, "/tree/max_postflop_players", "max_postflop_players must be from 2 to 10");
  if (sp.leaf.kind == LeafKind::kEqr && sp.max_postflop_players > kEqrMaxPlayers)
    add(d, Diagnostic::kError, "/tree/leaf_model",
        "EQR leaves are defined for flops of 2 or 3 players: max_postflop_players must be at most 3");
  if (sp.preflop.empty()) add(d, Diagnostic::kError, "/tree/preflop", "at least one preflop rule");
  const std::vector<std::string> names = position_names(n);
  int unconditional = -1;
  for (size_t r = 0; r < sp.preflop.size(); ++r) {
    const PreflopRule& rule = sp.preflop[r];
    const std::string ptr = "/tree/preflop/" + std::to_string(r);
    if (rule.allow == 0) add(d, Diagnostic::kError, ptr + "/allow", "a rule must allow at least one action");
    if (rule.raise.size() > size_t(kMaxRaiseSizes))
      add(d, Diagnostic::kError, ptr + "/raise", "at most 8 raise sizes per rule");
    if (!rule.raise.empty() && !(rule.allow & kAllowRaise))
      add(d, Diagnostic::kWarning, ptr + "/raise",
          "raise sizes without `raise` in `allow` are never offered");
    for (const auto& [key, list] : {std::pair{"position", &rule.when.position},
                                    std::pair{"aggressor_position", &rule.when.aggressor_position},
                                    std::pair{"opener_position", &rule.when.opener_position}})
      for (const std::string& pos : *list) {
        const bool alias = n == 2 && pos == "BTN";  // HU: BTN is the SB
        if (!alias && std::find(names.begin(), names.end(), pos) == names.end())
          add(d, Diagnostic::kWarning, ptr + "/when/" + key,
              "no seat has position " + pos + " with " + std::to_string(n) + " seats (never matches)");
      }
    if (unconditional >= 0)
      add(d, Diagnostic::kWarning, ptr + "/when",
          "unreachable: rule " + std::to_string(unconditional) + " matches every node");
    else if (rule.when.always())
      unconditional = int(r);
  }
  // MC21a: the edits' predicates name positions as rules do.
  if (sp.edits.size() > size_t(kMaxEdits))
    add(d, Diagnostic::kError, "/tree/edits", "at most " + std::to_string(kMaxEdits) + " tree edits");
  for (size_t i = 0; i < sp.edits.size(); ++i) {
    const PreflopEdit& e = sp.edits[i];
    if (!e.has_when) continue;
    const std::string ptr = "/tree/edits/" + std::to_string(i) + "/when";
    for (const auto& [key, list] : {std::pair{"position", &e.when.position},
                                    std::pair{"aggressor_position", &e.when.aggressor_position},
                                    std::pair{"opener_position", &e.when.opener_position}})
      for (const std::string& pos : *list)
        if (!(n == 2 && pos == "BTN") && std::find(names.begin(), names.end(), pos) == names.end())
          add(d, Diagnostic::kWarning, ptr + "/" + key,
              "no seat has position " + pos + " with " + std::to_string(n) + " seats (never matches)");
  }
  return d;
}

ParsedSpot parse_rules_spot(std::string_view text) {
  ParsedSpot out;
  Diagnostics& d = out.diagnostics;
  Reader rd{d};
  json doc = json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false);
  if (doc.is_discarded()) {
    add(d, Diagnostic::kError, "", "the spot is not JSON");
    return out;
  }
  std::string base;  // pointer prefix: "" for a spot, "/spot" inside a gs.spotdoc/2
  if (is_str(doc, "schema", "gs.spotdoc/2") && doc.contains("spot")) {
    doc = json(doc["spot"]);
    base = "/spot";
  }
  if (!is_str(doc, "schema", "gs.spot/2")) {
    add(d, Diagnostic::kError, base + "/schema", "not a gs.spot/2 document");
    return out;
  }
  if (!doc.contains("start") || !is_str(doc["start"], "street", "preflop")) {
    add(d, Diagnostic::kError, base + "/start/street", "the rule compiler needs a preflop-rooted spot");
    return out;
  }
  if (!doc.contains("tree") || !is_str(doc["tree"], "kind", "rules")) {
    add(d, Diagnostic::kError, base + "/tree/kind", "the rule compiler needs tree.kind \"rules\"");
    return out;
  }
  RulesSpot& sp = out.spot;
  constexpr int64_t kBig = int64_t(1) << 53;

  // game
  if (!doc.contains("game") || !doc["game"].is_object()) {
    add(d, Diagnostic::kError, base + "/game", "missing game");
    return out;
  }
  const json& g = doc["game"];
  const std::string gp = base + "/game";
  rd.integer(g, "chip_unit", gp, sp.chip_unit, 1, kBig);
  if (!g.contains("bb")) add(d, Diagnostic::kError, gp + "/bb", "missing bb");
  rd.integer(g, "bb", gp, sp.bb, 1, kBig);
  sp.sb = sp.bb / 2 / sp.chip_unit * sp.chip_unit;
  rd.integer(g, "sb", gp, sp.sb, 0, kBig);
  // game.variant and game.limit (plo.md §2.1; PL3r): the limit defaults by variant (nlhe: nl, plo4-6: pl); "fl"
  // is reserved. validate() checks the variant's name and seat limit.
  if (g.contains("variant")) {
    if (g["variant"].is_string())
      sp.variant = g["variant"].get<std::string>();
    else
      add(d, Diagnostic::kError, gp + "/variant", "variant must be a string (nlhe, plo4, plo5, plo6)");
  }
  sp.limit = variant_hole_cards(sp.variant) > 2 ? Limit::kPotLimit : Limit::kNoLimit;
  if (g.contains("limit")) {
    if (is_str(g, "limit", "nl"))
      sp.limit = Limit::kNoLimit;
    else if (is_str(g, "limit", "pl"))
      sp.limit = Limit::kPotLimit;
    else
      add(d, Diagnostic::kError, gp + "/limit",
          is_str(g, "limit", "fl") ? "fixed-limit (\"fl\") is reserved and not supported"
                                   : "must be \"nl\" (no-limit) or \"pl\" (pot-limit)");
  }
  if (g.contains("ante")) {
    const json& a = g["ante"];
    if (is_str(a, "mode", "none"))
      sp.ante_mode = AnteMode::kNone;
    else if (is_str(a, "mode", "each"))
      sp.ante_mode = AnteMode::kEach;
    else if (is_str(a, "mode", "bb"))
      sp.ante_mode = AnteMode::kBb;
    else
      add(d, Diagnostic::kError, gp + "/ante/mode", "ante mode must be none, each or bb");
    if (sp.ante_mode != AnteMode::kNone && a.is_object())
      rd.integer(a, "amount", gp + "/ante", sp.ante, 0, kBig);
  }

  // seats
  if (!doc.contains("seats") || !doc["seats"].is_array()) {
    add(d, Diagnostic::kError, base + "/seats", "missing seats");
    return out;
  }
  const json& seats = doc["seats"];
  for (size_t i = 0; i < seats.size(); ++i) {
    const std::string ptr = base + "/seats/" + std::to_string(i);
    const json& s = seats[i];
    if (!s.is_object() || !s.contains("id") || !s["id"].is_string()) {
      add(d, Diagnostic::kError, ptr + "/id", "a seat needs a string id");
      sp.ids.emplace_back();
    } else {
      sp.ids.push_back(s["id"].get<std::string>());
    }
    int64_t stack = 0;
    if (!s.is_object() || !s.contains("stack"))
      add(d, Diagnostic::kError, ptr + "/stack", "a seat needs a stack");
    else
      rd.integer(s, "stack", ptr, stack, 1, kBig);
    sp.stacks.push_back(stack);
  }

  // tree
  const json& t = doc["tree"];
  const std::string tp = base + "/tree";
  for (const auto& [k, v] : t.items())
    if (k != "kind" && k != "max_postflop_players" && k != "open_limps" && k != "capped_raises" &&
        k != "preflop" && k != "postflop" && k != "leaf_model" && k != "edits")
      add(d, Diagnostic::kError, tp + "/" + k, "unknown member `" + k + "` of a rules tree");
  rd.integer(t, "max_postflop_players", tp, sp.max_postflop_players, 2, kMaxSeats);
  if (t.contains("open_limps")) {
    if (!t["open_limps"].is_boolean())
      add(d, Diagnostic::kError, tp + "/open_limps", "open_limps must be true or false");
    else
      sp.open_limps = t["open_limps"].get<bool>();
  }
  // MC20a: rule 1's raises; absent = "allin" (the trees from before MC20a).
  if (t.contains("capped_raises")) {
    if (is_str(t, "capped_raises", "allin"))
      sp.capped_raises = CappedRaises::kAllIn;
    else if (is_str(t, "capped_raises", "rules"))
      sp.capped_raises = CappedRaises::kRules;
    else
      add(d, Diagnostic::kError, tp + "/capped_raises",
          "capped_raises must be \"allin\" (a capped seat raises all-in only) or \"rules\" (also its rule's "
          "sizes)");
  }
  if (!t.contains("preflop") || !t["preflop"].is_array()) {
    add(d, Diagnostic::kError, tp + "/preflop", "a rules tree needs a `preflop` rule list");
  } else {
    const json& rules = t["preflop"];
    sp.preflop.resize(rules.size());
    for (size_t r = 0; r < rules.size(); ++r)
      parse_preflop_rule(rules[r], tp + "/preflop/" + std::to_string(r), sp.preflop[r], rd, sp.limit);
  }
  // MC21a: tree.edits (spot_v2.md §5.9).
  if (t.contains("edits")) {
    const json& ej = t["edits"];
    if (!ej.is_array()) {
      add(d, Diagnostic::kError, tp + "/edits", "`edits` must be a list");
    } else if (ej.size() > size_t(kMaxEdits)) {
      add(d, Diagnostic::kError, tp + "/edits", "at most " + std::to_string(kMaxEdits) + " tree edits");
    } else {
      sp.edits.resize(ej.size());
      for (size_t i = 0; i < ej.size(); ++i) parse_edit(ej[i], tp + "/edits/" + std::to_string(i), sp.edits[i], rd);
    }
  }
  if (t.contains("postflop")) {
    if (!t["postflop"].is_array()) {
      add(d, Diagnostic::kError, tp + "/postflop", "`postflop` must be a list");
    } else {
      const json& rules = t["postflop"];
      sp.postflop.resize(rules.size());
      for (size_t r = 0; r < rules.size(); ++r)
        parse_postflop_rule(rules[r], tp + "/postflop/" + std::to_string(r), sp.postflop[r], rd);
    }
  }
  if (t.contains("leaf_model") && !t["leaf_model"].is_null()) parse_leaf_model(t["leaf_model"], tp + "/leaf_model", sp.leaf, rd);
  if (has_error(d)) return out;

  // Semantic checks; their pointers are relative to the spot, so prefix them inside a spot document.
  for (Diagnostic& x : validate(sp)) {
    x.pointer = base + x.pointer;
    d.push_back(std::move(x));
  }
  return out;
}

}  // namespace gs::mccfr::rules
