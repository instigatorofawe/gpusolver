// Richer best-responder trees and action translation (rich_tree.hpp).
#include "spot/rich_tree.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace gs::spot {

namespace {

using nlohmann::json;

// Street-start commitments per node (the commitments at the first node of its street), for relative sizes.
std::vector<std::array<int32_t, 2>> street_base(const ActionTree& t) {
  std::vector<std::array<int32_t, 2>> base(t.size());
  for (uint32_t i = 0; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    if (n.parent < 0 || t.node(uint32_t(n.parent)).kind == NodeKind::kChance) base[i] = n.commit;
    else base[i] = base[size_t(n.parent)];
  }
  return base;
}

// Bet or raise size of child `c` of decision `n` as a fraction of the pot after calling: (to - opponent's street
// commitment) / (pot + to_call). A pot-sized bet or raise is 1.
double rel_size(const ActionTree& t, const std::vector<std::array<int32_t, 2>>& base, uint32_t n, uint32_t c) {
  const TreeNode& nd = t.node(n);
  const int p = nd.player, o = 1 - p;
  const int32_t sa = nd.commit[p] - base[n][p], so = nd.commit[o] - base[n][o];
  const double pot = double(t.pot(n)) + double(so - sa);
  return pot > 0 ? double(t.node(c).action.amount - so) / pot : 0.0;
}

bool aggressive(ActionKind k) { return k == ActionKind::kBet || k == ActionKind::kRaise || k == ActionKind::kAllIn; }

void split_trim(const std::string& s, std::vector<std::string>& out) {
  out.clear();
  std::string cur;
  for (char ch : s + ",") {
    if (ch == ',') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else if (!std::isspace(static_cast<unsigned char>(ch))) {
      cur += ch;
    }
  }
}

}  // namespace

RichMap map_rich(const ActionTree& rich, const ActionTree& tmpl, int br) {
  RichMap m;
  m.to_tmpl.assign(rich.size(), -1);
  m.own.assign(rich.size(), {});
  const auto rb = street_base(rich), tb = street_base(tmpl);
  m.to_tmpl[0] = 0;
  // Node ids are ordered by street then depth, so a parent always precedes its children.
  for (uint32_t n = 0; n < rich.size(); ++n) {
    const TreeNode& rn = rich.node(n);
    const int32_t t = m.to_tmpl[n];
    if (t < 0) {
      if (rn.kind == NodeKind::kDecision && rn.player != br) ++m.unmapped_decisions;
      continue;
    }
    const TreeNode& tn = tmpl.node(uint32_t(t));
    if (rn.kind != tn.kind || rn.street != tn.street || (rn.kind == NodeKind::kDecision && rn.player != tn.player)) {
      m.to_tmpl[n] = -1;
      if (rn.kind == NodeKind::kDecision && rn.player != br) ++m.unmapped_decisions;
      continue;
    }
    const auto rk = rich.children(n);
    const auto tk = tmpl.children(uint32_t(t));
    if (rn.kind == NodeKind::kChance) {
      m.to_tmpl[rk[0]] = int32_t(tk[0]);
      continue;
    }
    if (rn.kind != NodeKind::kDecision) continue;
    // The template child that a rich child of kind `kind` and relative size x maps to: the same passive action,
    // or, for a bet / raise / all-in, all-in to all-in where both have it, else the pseudo-harmonic choice between
    // the template's neighbouring sizes (the likelier of the two), clamped to the smallest and largest.
    auto translate = [&](ActionKind kind, double x, bool nearest) -> int {
      if (!aggressive(kind)) {
        for (size_t j = 0; j < tk.size(); ++j)
          if (tmpl.node(tk[j]).action.kind == kind) return int(j);
        return -1;
      }
      std::vector<std::pair<double, int>> c;
      for (size_t j = 0; j < tk.size(); ++j) {
        const ActionKind k2 = tmpl.node(tk[j]).action.kind;
        if (kind == ActionKind::kAllIn && k2 == ActionKind::kAllIn) return int(j);
        if (aggressive(k2)) c.push_back({rel_size(tmpl, tb, uint32_t(t), tk[j]), int(j)});
      }
      if (c.empty()) return -1;
      std::sort(c.begin(), c.end());
      if (x <= c.front().first) return c.front().second;
      if (x >= c.back().first) return c.back().second;
      for (size_t j = 0; j + 1 < c.size(); ++j)
        if (x >= c[j].first && x <= c[j + 1].first) {
          if (nearest) return std::abs(x - c[j].first) <= std::abs(c[j + 1].first - x) ? c[j].second : c[j + 1].second;
          return pseudo_harmonic_low(c[j].first, c[j + 1].first, x) >= 0.5 ? c[j].second : c[j + 1].second;
        }
      return c.back().second;
    };
    if (rn.player == br) {
      for (size_t a = 0; a < rk.size(); ++a) {
        const TreeNode& c = rich.node(rk[a]);
        const int j = translate(c.action.kind, aggressive(c.action.kind) ? rel_size(rich, rb, n, rk[a]) : 0, false);
        if (j >= 0) m.to_tmpl[rk[a]] = int32_t(tk[size_t(j)]);
      }
      continue;
    }
    // The blueprint's seat: each template action goes to the rich action of the same kind and the nearest relative
    // size (its own sizes are unchanged, so this is exact unless an earlier translation changed the pot); a rich
    // action no template action goes to keeps the template node it is closest to (it is never played).
    m.own[n].fill(-1);
    for (size_t j = 0; j < tk.size(); ++j) {
      const TreeNode& c = tmpl.node(tk[j]);
      int best = -1;
      double bd = 1e300;
      for (size_t a = 0; a < rk.size(); ++a) {
        const ActionKind k2 = rich.node(rk[a]).action.kind;
        if (aggressive(c.action.kind) != aggressive(k2)) continue;
        if (!aggressive(k2)) {
          if (k2 == c.action.kind) best = int(a);
          continue;
        }
        if (c.action.kind == ActionKind::kAllIn && k2 == ActionKind::kAllIn) {
          best = int(a);
          bd = -1;
          continue;
        }
        const double dd = std::abs(rel_size(rich, rb, n, rk[a]) - rel_size(tmpl, tb, uint32_t(t), tk[j]));
        if (dd < bd) {
          bd = dd;
          best = int(a);
        }
      }
      m.own[n][j] = int8_t(best);
      if (best >= 0 && m.to_tmpl[rk[size_t(best)]] < 0) m.to_tmpl[rk[size_t(best)]] = int32_t(tk[j]);
    }
    for (size_t a = 0; a < rk.size(); ++a) {
      if (m.to_tmpl[rk[a]] >= 0) continue;
      const TreeNode& c = rich.node(rk[a]);
      const int j = translate(c.action.kind, aggressive(c.action.kind) ? rel_size(rich, rb, n, rk[a]) : 0, true);
      if (j >= 0) m.to_tmpl[rk[a]] = int32_t(tk[size_t(j)]);
    }
  }
  return m;
}

double pseudo_harmonic_low(double a, double b, double x) {
  if (!(b > a)) return 1.0;
  return ((b - x) * (1 + a)) / ((b - a) * (1 + x));
}

std::string richer_spot(const std::string& spot_json, int player, const std::string& extra_bets,
                        std::vector<std::string>* not_extended) {
  json s = json::parse(spot_json);
  json& t = s.at("tree");
  if (t.value("kind", "") != "sizes") throw std::invalid_argument("T2 needs a sizes tree");
  const bool pio = t.value("syntax", "engine") == "pio";
  const json& seats = s.at("seats");
  const std::string sid = seats.at(size_t(player)).at("id").get<std::string>();
  const std::string other = seats.at(size_t(1 - player)).at("id").get<std::string>();
  const std::string role = player == 0 ? "OOP" : "IP";
  std::vector<std::string> extra;
  split_trim(extra_bets, extra);
  for (const std::string& e : extra) {
    char* end = nullptr;
    const double v = std::strtod(e.c_str(), &end);
    if (end == e.c_str() || !(*end == 0 || (*end == '%' && end[1] == 0)) || !(v > 0))
      throw std::invalid_argument("T2 sizes: \"" + e + "\" is not a pot percentage");
  }
  if (not_extended) not_extended->clear();
  auto skip = [&](const std::string& ptr) {
    if (not_extended) not_extended->push_back(ptr);
  };
  // A size list ("33,75" or "33%,75%") with the extra sizes appended, those it already has left out.
  auto extend = [&](const std::string& list) {
    std::vector<std::string> toks;
    split_trim(list, toks);
    std::vector<double> have;
    for (const std::string& k : toks) {
      char* end = nullptr;
      const double v = std::strtod(k.c_str(), &end);
      if (end != k.c_str() && (*end == 0 || (*end == '%' && end[1] == 0))) have.push_back(v);
    }
    for (const std::string& x : extra) {
      const double v = std::strtod(x.c_str(), nullptr);
      if (std::any_of(have.begin(), have.end(), [&](double h) { return std::abs(h - v) < 1e-9; })) continue;
      std::ostringstream os;
      os << v;
      toks.push_back(os.str() + (pio ? "" : "%"));
      have.push_back(v);
    }
    std::string joined;
    for (const std::string& k : toks) joined += (joined.empty() ? "" : ",") + k;
    return joined;
  };
  bool any = false;
  // 1. The seat's regular bet sizes per street.
  for (const char* st : {"flop", "turn", "river"}) {
    if (!t["sizes"].contains(st)) continue;
    for (json& e : t["sizes"][st]) {
      const bool mine = (e.contains("seat") && e["seat"] == sid) || (e.contains("role") && e["role"] == role);
      if (!mine) continue;
      any = true;
      e["bet"] = extend(e.value("bet", std::string()));
    }
  }
  if (!any) throw std::invalid_argument("T2: the sizes tree names no entry for seat " + sid);
  // 2. OOP's donk sizes (turn, river): "" means the regular sizes (extended above); "none" means no donk bet at all,
  // which stays so (an extra size there would be a bet the blueprint has no node for).
  if (player == 0 && t["sizes"].contains("donk") && t["sizes"]["donk"].is_object())
    for (const char* st : {"turn", "river"}) {
      json& dk = t["sizes"]["donk"];
      if (!dk.contains(st) || !dk[st].is_string()) continue;
      std::string v = dk[st].get<std::string>();
      std::string low;
      for (char ch : v)
        if (!std::isspace(static_cast<unsigned char>(ch))) low += char(std::tolower(static_cast<unsigned char>(ch)));
      if (low.empty()) continue;
      if (low == "none") {
        skip(std::string("/tree/sizes/donk/") + st);
        continue;
      }
      dk[st] = extend(v);
    }
  // 3. Edits that set bet sizes (replace_sizes with "bet"): the seat's own get the sizes; one for both seats is split
  // into one per seat (subtree scope), or given to the seat when it acts at the node (node scope).
  if (t.contains("edits") && t["edits"].is_array()) {
    json out = json::array();
    const json edits = t["edits"];
    for (size_t i = 0; i < edits.size(); ++i) {
      const json& e = edits[i];
      if (!e.is_object() || e.value("op", "") != "replace_sizes" || !e.contains("bet") || !e["bet"].is_string()) {
        out.push_back(e);
        continue;
      }
      const std::string ptr = "/tree/edits/" + std::to_string(i) + "/bet";
      if (e.contains("seat")) {
        json c = e;
        if (e["seat"] == sid) c["bet"] = extend(e["bet"].get<std::string>());
        out.push_back(c);
        continue;
      }
      if (e.value("scope", "subtree") == "node") {
        // The actor at `at`: heads-up postflop, OOP first on each street, so the parity of the actions since the
        // last deal.
        const std::string at = e.value("at", "-");
        int k = 0;
        if (at != "-") {
          size_t pos = 0;
          for (;;) {
            const size_t sl = at.find('/', pos);
            const std::string step = at.substr(pos, sl == std::string::npos ? std::string::npos : sl - pos);
            k = step == "D*" ? 0 : k + 1;
            if (sl == std::string::npos) break;
            pos = sl + 1;
          }
        }
        json c = e;
        if (k % 2 == player) {
          c["seat"] = sid;
          c["bet"] = extend(e["bet"].get<std::string>());
        }
        out.push_back(c);
        continue;
      }
      json mine = e, theirs = e;
      mine["seat"] = sid;
      mine["bet"] = extend(e["bet"].get<std::string>());
      theirs["seat"] = other;
      out.push_back(mine);
      out.push_back(theirs);
    }
    t["edits"] = out;
  }
  // 4. One size after a raise applies to both seats alike: left as it is.
  if (t.contains("one_size_after_raise") && t["one_size_after_raise"].is_object() &&
      t["one_size_after_raise"].contains("bet"))
    skip("/tree/one_size_after_raise/bet");
  return s.dump();
}

}  // namespace gs::spot
