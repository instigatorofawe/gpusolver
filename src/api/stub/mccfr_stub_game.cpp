// nlhe_mccfr_stub: gs.spot/2 parsing and the public preflop tree (the reference rule semantics of
// docs/design/spot_v2.md §5; a port of tools/mccfr/rules_tree.py, pinned to it by tests/api/test_mccfr_stub.cpp).
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/range.hpp"

namespace gs::api::stub {

namespace {

using nlohmann::json;

McSize parse_size(const std::string& expr) {
  McSize s;
  std::string e = expr;
  const size_t plus = e.find('+');
  if (plus != std::string::npos) {
    const std::string suffix = e.substr(plus + 1);
    const std::string tail = "bb/caller";
    if (suffix.size() <= tail.size() || suffix.compare(suffix.size() - tail.size(), tail.size(), tail) != 0)
      throw std::invalid_argument("bad preflop size: " + expr);
    s.per_caller_bb = std::stod(suffix.substr(0, suffix.size() - tail.size()));
    if (!(s.per_caller_bb > 0)) throw std::invalid_argument("bad preflop size: " + expr);
    e = e.substr(0, plus);
  }
  if (e.size() > 2 && e.compare(e.size() - 2, 2, "bb") == 0) {
    s.unit = 'b';
    e.resize(e.size() - 2);
  } else if (!e.empty() && (e.back() == 'x' || e.back() == 'c')) {
    s.unit = e.back();
    e.pop_back();
  } else {
    throw std::invalid_argument("bad preflop size: " + expr);
  }
  size_t used = 0;
  s.value = std::stod(e, &used);
  if (used != e.size() || !(s.value > 0)) throw std::invalid_argument("bad preflop size: " + expr);
  return s;
}

std::vector<std::string> strings(const json& j) {
  std::vector<std::string> out;
  if (j.is_string()) out.push_back(j.get<std::string>());
  else if (j.is_array())
    for (const auto& x : j) out.push_back(x.get<std::string>());
  return out;
}

McRule parse_rule(const json& r) {
  McRule m;
  if (r.contains("when")) {
    const json& w = r["when"];
    auto i = [&](const char* k, int& out) {
      if (w.contains(k)) out = w[k].get<int>();
    };
    auto d = [&](const char* k, double& out) {
      if (w.contains(k)) out = w[k].get<double>();
    };
    i("level", m.level);
    i("level_gte", m.level_gte);
    i("level_lte", m.level_lte);
    i("in_pot_after_gte", m.in_pot_after_gte);
    i("in_pot_after_lte", m.in_pot_after_lte);
    i("limpers_gte", m.limpers_gte);
    i("callers_gte", m.callers_gte);
    d("eff_bb_lte", m.eff_bb_lte);
    d("eff_bb_gte", m.eff_bb_gte);
    if (w.contains("facing")) m.facing = strings(w["facing"]);
    if (w.contains("position")) m.position = strings(w["position"]);
    if (w.contains("seat")) m.seat = strings(w["seat"]);
    if (w.contains("ip_vs_aggressor")) m.ip_vs_aggressor = w["ip_vs_aggressor"].get<bool>() ? 1 : 0;
  }
  for (const std::string& a : strings(r.at("allow"))) {
    if (a == "fold") m.fold = true;
    else if (a == "check") m.check = true;
    else if (a == "call") m.call = true;
    else if (a == "raise") m.raise = true;
    else if (a == "allin") m.allin = true;
    else throw std::invalid_argument("unknown preflop action: " + a);
  }
  if (r.contains("raise"))
    for (const std::string& s : strings(r["raise"])) m.sizes.push_back(parse_size(s));
  return m;
}

int64_t round_chips(double x, double unit) { return int64_t(std::floor(x / unit + 0.5) * unit + 0.5); }

// The betting state while the tree is expanded (rules_tree.py State).
struct St {
  std::vector<int64_t> commit, behind, dead;
  std::vector<uint8_t> folded, vol, acted, can_raise;
  int level = 0, last_aggressor = -1, callers = 0, limpers = 0, to_act = 0;
  int64_t current_bet = 0, min_raise_inc = 0;
  bool allin_bet = false;
  int n() const { return int(commit.size()); }
  // In the pot for the cap: live and entered voluntarily, or all-in (a blind or ante can do that).
  bool counted(int q) const { return !folded[size_t(q)] && (vol[size_t(q)] || behind[size_t(q)] == 0); }
  int in_pot() const {
    int k = 0;
    for (int q = 0; q < n(); ++q) k += counted(q);
    return k;
  }
  int in_pot_after(int p) const { return in_pot() + (counted(p) ? 0 : 1); }
  int live() const {
    int k = 0;
    for (int q = 0; q < n(); ++q) k += !folded[q];
    return k;
  }
};

const char* facing_of(const St& s) {
  if (s.allin_bet) return "allin";
  if (s.level >= 1) return "raise";
  return s.limpers > 0 ? "limp" : "unopened";
}

bool contains(const std::vector<std::string>& v, const std::string& x) {
  return std::find(v.begin(), v.end(), x) != v.end();
}

const char* pot_type(int level) {
  switch (level) {
    case 0: return "limped";
    case 1: return "srp";
    case 2: return "3bp";
    case 3: return "4bp";
    default: return "5bp+";
  }
}

}  // namespace

std::vector<std::string> mc_position_names(int n) {
  if (n == 2) return {"BB", "SB"};
  const int m = n - 2;
  std::vector<std::string> out{"SB", "BB"};
  const std::vector<std::string> tail{"HJ", "CO", "BTN"};
  if (m <= 3) {
    out.insert(out.end(), tail.end() - m, tail.end());
  } else if (m == 4) {
    out.push_back("UTG");
    out.insert(out.end(), tail.begin(), tail.end());
  } else {
    out.push_back("UTG");
    for (int i = 1; i < m - 4; ++i) out.push_back("UTG+" + std::to_string(i));
    out.push_back("LJ");
    out.insert(out.end(), tail.begin(), tail.end());
  }
  return out;
}

const std::string& default_mc_spot_json() {
  static const std::string s =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"},)"
      R"("rake":{"pct":0}},"seats":[{"id":"SB","stack":10000},{"id":"BB","stack":10000},{"id":"UTG","stack":10000},)"
      R"({"id":"HJ","stack":10000},{"id":"CO","stack":10000},{"id":"BTN","stack":10000}],"start":{"street":"preflop"},)"
      R"("tree":{"kind":"rules","max_postflop_players":2,"preflop":[)"
      R"({"when":{"facing":"unopened","position":["SB"]},"allow":["fold","call","raise"],"raise":["3bb"]},)"
      R"({"when":{"facing":"unopened"},"allow":["fold","raise"],"raise":["2.5bb"]},)"
      R"({"when":{"facing":"limp","position":["BB"]},"allow":["check","raise"],"raise":["4x"]},)"
      R"({"when":{"level":1,"position":["SB","BB"]},"allow":["fold","call","raise","allin"],"raise":["4x"]},)"
      R"({"when":{"level":1},"allow":["fold","call","raise","allin"],"raise":["3x"]},)"
      R"({"when":{"level":2},"allow":["fold","call","raise","allin"],"raise":["2.2x"]},)"
      R"({"allow":["fold","call","allin"]}]}})";
  return s;
}

McSpot parse_mc_spot(const std::string& text) {
  McSpot sp;
  const std::string& src = text.empty() ? default_mc_spot_json() : text;
  json doc;
  try {
    doc = json::parse(src);
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("spot is not JSON: ") + e.what());
  }
  if (doc.is_object() && doc.value("schema", "") == "gs.spotdoc/2" && doc.contains("spot")) doc = doc["spot"];
  if (!doc.is_object() || doc.value("schema", "") != "gs.spot/2")
    throw std::invalid_argument("nlhe_mccfr_stub needs a gs.spot/2 document (schema)");
  try {
    if (doc.at("start").value("street", "") != "preflop")
      throw std::invalid_argument("nlhe_mccfr_stub needs a preflop-rooted spot (start.street)");
    const json& tree = doc.at("tree");
    if (tree.value("kind", "") != "rules") throw std::invalid_argument("nlhe_mccfr_stub needs tree.kind rules");
    const json& g = doc.at("game");
    sp.chip_unit = g.value("chip_unit", 1.0);
    sp.bb = int64_t(std::llround(g.at("bb").get<double>()));
    sp.sb = g.contains("sb") ? int64_t(std::llround(g["sb"].get<double>())) : sp.bb / 2;
    if (g.contains("ante")) {
      sp.ante_mode = g["ante"].value("mode", "none");
      sp.ante = sp.ante_mode == "none" ? 0 : int64_t(std::llround(g["ante"].value("amount", 0.0)));
    }
    const json& seats = doc.at("seats");
    sp.n = int(seats.size());
    if (sp.n < 2 || sp.n > 10) throw std::invalid_argument("2 to 10 seats (seats)");
    sp.positions = mc_position_names(sp.n);
    for (const json& s : seats) {
      sp.ids.push_back(s.at("id").get<std::string>());
      sp.stack.push_back(int64_t(std::llround(s.at("stack").get<double>())));
      const Range r = s.contains("range") ? Range::parse(s["range"].get<std::string>()) : Range::full();
      if (r.empty()) throw std::invalid_argument("empty range for seat " + sp.ids.back());
      sp.weights.push_back(r.weights());
    }
    for (int i = 0; i < sp.n; ++i)
      for (int j = 0; j < i; ++j)
        if (sp.ids[size_t(i)] == sp.ids[size_t(j)]) throw std::invalid_argument("duplicate seat id " + sp.ids[size_t(i)]);
    sp.max_post = tree.value("max_postflop_players", 2);
    sp.open_limps = tree.value("open_limps", false);
    for (const json& r : tree.at("preflop")) sp.rules.push_back(parse_rule(r));
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("bad gs.spot/2 document: ") + e.what());
  } catch (const RangeParseError& e) {
    throw std::invalid_argument(std::string("bad range: ") + e.what());
  }
  sp.spot_json = src;
  return sp;
}

int64_t McNode::pot() const {
  int64_t p = 0;
  for (size_t q = 0; q < commit.size(); ++q) p += commit[q] + dead[q];
  return p;
}
int McNode::live() const {
  int k = 0;
  for (uint8_t f : folded) k += !f;
  return k;
}

McTree::McTree(McSpot spot) : spot_(std::move(spot)) {
  const McSpot& sp = spot_;
  const int n = sp.n;
  const int sb_seat = n == 2 ? 1 : 0, bb_seat = n == 2 ? 0 : 1;

  St st;
  st.commit.assign(size_t(n), 0);
  st.dead.assign(size_t(n), 0);
  st.behind = sp.stack;
  st.folded.assign(size_t(n), 0);
  st.vol.assign(size_t(n), 0);
  st.acted.assign(size_t(n), 0);
  st.can_raise.assign(size_t(n), 1);
  if (sp.ante_mode == "each") {
    for (int s = 0; s < n; ++s) {
      st.dead[size_t(s)] = std::min(sp.ante, st.behind[size_t(s)]);
      st.behind[size_t(s)] -= st.dead[size_t(s)];
    }
  } else if (sp.ante_mode == "bb") {
    st.dead[size_t(bb_seat)] = std::min(sp.ante, st.behind[size_t(bb_seat)]);
    st.behind[size_t(bb_seat)] -= st.dead[size_t(bb_seat)];
  }
  for (auto [seat, amt] : {std::pair{sb_seat, sp.sb}, std::pair{bb_seat, sp.bb}}) {
    const int64_t c = std::min(amt, st.behind[size_t(seat)]);
    st.commit[size_t(seat)] += c;
    st.behind[size_t(seat)] -= c;
  }
  // A short blind is all-in for less; the bet to call stays the full big blind (spot_v2.md §5.1).
  st.current_bet = std::max(sp.bb, *std::max_element(st.commit.begin(), st.commit.end()));
  st.min_raise_inc = sp.bb;
  st.to_act = (bb_seat + 1) % n;

  auto eff_allin = [&](const St& s, int p) {
    int64_t other = 0;
    for (int q = 0; q < n; ++q)
      if (q != p && !s.folded[size_t(q)]) other = std::max(other, s.commit[size_t(q)] + s.behind[size_t(q)]);
    return std::min(s.commit[size_t(p)] + s.behind[size_t(p)], other);
  };
  // A call never puts in chips nobody can match.
  auto call_to = [&](const St& s, int p) { return std::min(s.current_bet, eff_allin(s, p)); };
  auto matches = [&](const St& s, int p, const McRule& r) {
    if (r.level >= 0 && s.level != r.level) return false;
    if (r.level_gte >= 0 && s.level < r.level_gte) return false;
    if (r.level_lte >= 0 && s.level > r.level_lte) return false;
    if (!r.facing.empty() && !contains(r.facing, facing_of(s))) return false;
    if (!r.position.empty()) {
      const bool btn_alias = n == 2 && p == sb_seat && contains(r.position, "BTN");
      if (!contains(r.position, sp.positions[size_t(p)]) && !btn_alias) return false;
    }
    if (!r.seat.empty() && !contains(r.seat, sp.ids[size_t(p)])) return false;
    if (r.ip_vs_aggressor >= 0) {
      if (s.last_aggressor < 0) return false;
      if ((p > s.last_aggressor) != (r.ip_vs_aggressor == 1)) return false;
    }
    const int after = s.in_pot_after(p);
    if (r.in_pot_after_gte >= 0 && after < r.in_pot_after_gte) return false;
    if (r.in_pot_after_lte >= 0 && after > r.in_pot_after_lte) return false;
    if (r.limpers_gte >= 0 && s.limpers < r.limpers_gte) return false;
    if (r.callers_gte >= 0 && s.callers < r.callers_gte) return false;
    if (r.eff_bb_lte >= 0 || r.eff_bb_gte >= 0) {
      int64_t other = 0;
      for (int q = 0; q < n; ++q)
        if (q != p && !s.folded[size_t(q)]) other = std::max(other, sp.stack[size_t(q)]);
      const double eff = double(std::min(sp.stack[size_t(p)], other)) / double(sp.bb);
      if (r.eff_bb_lte >= 0 && eff > r.eff_bb_lte) return false;
      if (r.eff_bb_gte >= 0 && eff < r.eff_bb_gte) return false;
    }
    return true;
  };

  // A limp (rule 4a, rules_tree.py is_limp): at level 0, a call or check by a seat other than the big blind
  // after which the actor and at least one other live seat still have chips behind.
  auto is_limp = [&](const St& s, int p, int64_t to) {
    if (s.level != 0 || p == bb_seat || s.behind[size_t(p)] - (to - s.commit[size_t(p)]) <= 0) return false;
    for (int q = 0; q < n; ++q)
      if (q != p && !s.folded[size_t(q)] && s.behind[size_t(q)] > 0) return true;
    return false;
  };
  // The actor is the small blind and every seat other than the two blinds has folded.
  auto folded_to_sb = [&](const St& s, int p) {
    if (p != sb_seat) return false;
    for (int q = 0; q < n; ++q)
      if (q != sb_seat && q != bb_seat && !s.folded[size_t(q)]) return false;
    return true;
  };
  // May the actor call or check to street bet-to `to`? Rules 4-6 of spot_v2.md §5.3 (rules_tree.py
  // passive_ok).
  auto passive_ok = [&](const St& s, int p, int64_t to, bool capped) {
    // Rule 4a: without open_limps the only limp is the SB completing when folded to.
    if (!sp.open_limps && is_limp(s, p, to) && !folded_to_sb(s, p)) return false;
    if (s.level == 0 && !s.counted(p)) {
      // Rule 4b: a limp or check counts every other live seat that has matched the bet and can still check.
      int pending = 0;
      for (int q = 0; q < n; ++q)
        pending += q != p && !s.folded[size_t(q)] && !s.counted(q) && s.commit[size_t(q)] >= s.current_bet;
      if (s.in_pot_after(p) + pending > sp.max_post) return false;
    }
    if (!capped) return true;
    if (s.commit[size_t(p)] + s.behind[size_t(p)] > to) {
      // Rule 5: keeping chips needs no other live seat with chips behind that has already matched the bet
      // (the later deep stack is restricted; preflop_scope.md §9.1 #15).
      for (int q = 0; q < n; ++q)
        if (q != p && !s.folded[size_t(q)] && s.behind[size_t(q)] > 0 && s.commit[size_t(q)] >= s.current_bet)
          return false;
      return true;
    }
    // Rule 6: an all-in call allows at most one other live seat that has matched the bet with chips behind.
    int matched = 0;
    for (int q = 0; q < n; ++q)
      matched +=
          q != p && !s.folded[size_t(q)] && s.behind[size_t(q)] > 0 && s.commit[size_t(q)] >= s.current_bet;
    return matched <= 1;
  };

  struct Act {
    ActionKind kind;
    int64_t to;
  };
  auto legal = [&](const St& s, int p) {
    std::vector<Act> acts;
    const int64_t to_call = s.current_bet - s.commit[size_t(p)];
    const int64_t allin_to = eff_allin(s, p);
    const bool capped = s.in_pot_after(p) > sp.max_post;
    McRule rule;  // no matching rule: passive options only
    rule.fold = rule.check = rule.call = true;
    if (capped) {
      rule = McRule{};
      rule.fold = rule.check = rule.allin = true;
    } else {
      for (const McRule& r : sp.rules)
        if (matches(s, p, r)) {
          rule = r;
          break;
        }
    }
    const bool can_raise = s.can_raise[size_t(p)] != 0;
    bool fold_ok = rule.fold && to_call > 0;
    bool check_ok = rule.check && to_call == 0;
    bool call_ok = to_call > 0 && (rule.call || (rule.allin && (allin_to <= s.current_bet || !can_raise)));
    bool allin_ok = rule.allin && can_raise && allin_to > s.current_bet;
    const int64_t call_amount = call_to(s, p);
    // Rules 4-6 (spot_v2.md §5.3) remove a passive action; the actor keeps fold facing a bet, else the
    // all-in.
    if (check_ok && !passive_ok(s, p, s.commit[size_t(p)], capped)) {
      check_ok = false;
      allin_ok = can_raise && allin_to > s.current_bet;
    }
    if (call_ok && !passive_ok(s, p, call_amount, capped)) {
      call_ok = false;
      fold_ok = true;
    }
    if (fold_ok) acts.push_back({ActionKind::kFold, s.commit[size_t(p)]});
    if (check_ok) acts.push_back({ActionKind::kCheck, s.commit[size_t(p)]});
    if (call_ok) acts.push_back({ActionKind::kCall, call_amount});
    std::vector<int64_t> raises;
    if (rule.raise && can_raise && allin_to > s.current_bet) {
      const int64_t min_to = s.current_bet + s.min_raise_inc;
      for (const McSize& z : rule.sizes) {
        double to = z.unit == 'b' ? z.value * double(sp.bb) : z.unit == 'x' ? z.value * double(s.current_bet) : z.value;
        to += z.per_caller_bb * double(sp.bb) * s.callers;
        int64_t t = std::max(round_chips(to, sp.chip_unit), min_to);
        if (t >= allin_to) continue;
        if (std::find(raises.begin(), raises.end(), t) == raises.end()) raises.push_back(t);
      }
      std::sort(raises.begin(), raises.end());
    }
    for (int64_t t : raises) acts.push_back({ActionKind::kRaise, t});
    if (allin_ok) acts.push_back({ActionKind::kAllIn, allin_to});
    return acts;
  };
  auto apply = [&](const St& s0, int p, const Act& a) {
    St s = s0;
    if (a.kind == ActionKind::kFold) {
      s.folded[size_t(p)] = 1;
    } else {
      s.behind[size_t(p)] -= a.to - s.commit[size_t(p)];
      s.commit[size_t(p)] = a.to;
      s.vol[size_t(p)] = 1;
      if (a.to > s.current_bet) {
        const int64_t inc = a.to - s.current_bet;
        const bool full = inc >= s.min_raise_inc;
        for (int q = 0; q < n; ++q) {
          if (q == p) continue;
          if (full) s.can_raise[size_t(q)] = 1;
          else if (s.acted[size_t(q)]) s.can_raise[size_t(q)] = 0;
          s.acted[size_t(q)] = 0;
        }
        if (full) s.min_raise_inc = inc;
        ++s.level;
        s.last_aggressor = p;
        s.callers = 0;
        s.current_bet = a.to;
        s.allin_bet = a.kind == ActionKind::kAllIn;  // the effective all-in, even when it keeps chips behind
      } else if (a.kind == ActionKind::kCall) {
        ++s.callers;
        if (s.level == 0) ++s.limpers;
      }
    }
    s.acted[size_t(p)] = 1;
    s.to_act = (p + 1) % n;
    return s;
  };
  auto next_actor = [&](const St& s) {
    for (int i = 0; i < n; ++i) {
      const int q = (s.to_act + i) % n;
      if (s.folded[size_t(q)] || s.behind[size_t(q)] == 0) continue;
      if (!s.acted[size_t(q)] || s.commit[size_t(q)] < s.current_bet) return q;
    }
    return -1;
  };
  auto make_action = [&](const St& s, int p, const Act& a) {
    Action x;
    x.kind = a.kind;
    x.seat = p;
    x.street_to = a.to;
    x.total_commit = a.to;
    const int64_t to_call = s.current_bet - s.commit[size_t(p)];
    int64_t pot = 0;
    for (int q = 0; q < n; ++q) pot += s.commit[size_t(q)] + s.dead[size_t(q)];
    switch (a.kind) {
      case ActionKind::kFold:
        x.token = "F";
        x.label = "Fold";
        break;
      case ActionKind::kCheck:
        x.token = "X";
        x.label = "Check";
        break;
      case ActionKind::kCall:
        x.token = "C";
        x.label = s.level == 0 ? (p == sb_seat && s.limpers == 0 ? "Complete" : "Limp") : "Call";
        break;
      default: {
        x.token = (a.kind == ActionKind::kRaise ? "R" : "A") + std::to_string(a.to);
        const double denom = double(pot + to_call);
        x.pot_fraction = denom > 0 ? double(a.to) / denom : 0;
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s %g bb", a.kind == ActionKind::kRaise ? "Raise to" : "All-in",
                      double(a.to) / double(sp.bb));
        x.label = buf;
        const double f = x.pot_fraction;
        x.bucket = a.kind == ActionKind::kAllIn ? SizeBucket::kAllIn
                   : f < 0.40                   ? SizeBucket::kSmall
                   : f <= 0.80                  ? SizeBucket::kMedium
                   : f <= 1.25                  ? SizeBucket::kLarge
                                                : SizeBucket::kOverbet;
      }
    }
    return x;
  };

  std::function<int32_t(const St&, int32_t, int32_t, const std::string&)> rec =
      [&](const St& s, int32_t parent, int32_t index, const std::string& path) -> int32_t {
    const int32_t id = int32_t(nodes_.size());
    nodes_.emplace_back();
    {
      McNode& nd = nodes_.back();
      nd.parent = parent;
      nd.index_in_parent = index;
      nd.path = path.empty() ? "-" : path;
      nd.commit = s.commit;
      nd.dead = s.dead;
      nd.behind = s.behind;
      nd.folded = s.folded;
      nd.level = s.level;
    }
    if (s.live() == 1) {
      nodes_[size_t(id)].kind = McKind::kFold;
      ++counts_.fold_terminals;
      return id;
    }
    int p = next_actor(s);
    if (p >= 0) {
      bool others = false;
      for (int q = 0; q < n; ++q)
        if (q != p && !s.folded[size_t(q)] && s.behind[size_t(q)] > 0) others = true;
      if (!others && s.commit[size_t(p)] >= call_to(s, p)) p = -1;
    }
    if (p < 0) {
      int with_chips = 0;
      for (int q = 0; q < n; ++q) with_chips += !s.folded[size_t(q)] && s.behind[size_t(q)] > 0;
      if (with_chips <= 1) {
        nodes_[size_t(id)].kind = McKind::kShowdown;
        ++counts_.allin_terminals;
        ++counts_.allin_by_players[size_t(s.live())];
        return id;
      }
      if (s.live() > sp.max_post)
        throw std::logic_error("/tree: multiway flop root under max_postflop_players at " +
                               nodes_[size_t(id)].path + " (internal error: spot_v2.md §5.5)");
      nodes_[size_t(id)].kind = McKind::kFlop;
      nodes_[size_t(id)].pot_type = pot_type(s.level);
      ++counts_.flop_roots;
      return id;
    }
    const std::vector<Act> acts = legal(s, p);
    if (acts.empty())
      throw std::invalid_argument("/tree/preflop: no legal action at " + nodes_[size_t(id)].path +
                                  " (the matching rule offers nothing legal there)");
    ++counts_.decisions;
    counts_.actions += int64_t(acts.size());
    {
      McNode& nd = nodes_[size_t(id)];
      nd.kind = McKind::kDecision;
      nd.actor = p;
      for (const Act& a : acts) nd.actions.push_back(make_action(s, p, a));
    }
    for (size_t i = 0; i < acts.size(); ++i) {
      const std::string tok = nodes_[size_t(id)].actions[i].token;
      const int32_t child = rec(apply(s, p, acts[i]), id, int32_t(i), path.empty() ? tok : path + "/" + tok);
      nodes_[size_t(id)].children.push_back(child);
    }
    return id;
  };
  rec(st, -1, -1, "");
}

std::vector<int32_t> McTree::walk(const std::string& path, Status& err) const {
  err = {};
  std::vector<int32_t> ids{0};
  if (path == "-" || path.empty()) return ids;
  size_t pos = 0;
  while (pos <= path.size()) {
    size_t end = path.find('/', pos);
    if (end == std::string::npos) end = path.size();
    std::string step = path.substr(pos, end - pos);
    if (step.empty()) {
      err = {Code::kInvalidArgument, "empty path step", std::to_string(pos)};
      return {};
    }
    const McNode& cur = nodes_[size_t(ids.back())];
    std::string seat;
    const size_t colon = step.find(':');
    if (colon != std::string::npos) {
      seat = step.substr(0, colon);
      step = step.substr(colon + 1);
    }
    if (!step.empty() && step[0] == 'D') {
      err = {Code::kNotFound, cur.kind == McKind::kFlop ? "postflop is not part of this solution" : "not a chance node",
             step};
      return {};
    }
    if (cur.kind != McKind::kDecision) {
      err = {Code::kNotFound, "no action after a terminal", step};
      return {};
    }
    if (!seat.empty() && seat != spot_.ids[size_t(cur.actor)]) {
      err = {Code::kInvalidArgument, "seat prefix does not match the actor", seat + ":" + step};
      return {};
    }
    int32_t next = -1;
    for (size_t i = 0; i < cur.actions.size(); ++i)
      if (cur.actions[i].token == step) next = cur.children[i];
    if (next < 0) {
      const bool well_formed = step == "F" || step == "X" || step == "C" ||
                               ((step[0] == 'R' || step[0] == 'A' || step[0] == 'B') && step.size() > 1 &&
                                std::all_of(step.begin() + 1, step.end(), [](char c) { return c >= '0' && c <= '9'; }));
      err = {well_formed ? Code::kNotFound : Code::kInvalidArgument, well_formed ? "no such action" : "malformed step",
             step};
      return {};
    }
    ids.push_back(next);
    if (end == path.size()) break;
    pos = end + 1;
  }
  return ids;
}

}  // namespace gs::api::stub
