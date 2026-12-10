// MC11: T1-T3 on one heads-up flop root of a blueprint (flop_eval.hpp; docs/design/mc11.md §3).
#include "api/flop_eval.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "spot/spot.hpp"

namespace gs::api::detail {

// The engine's kinds, not gs::api's namesakes.
using gs::ActionKind;
using gs::NodeKind;
using gs::Street;
using gs::street_index;

namespace {

using nlohmann::json;
constexpr uint16_t kNoBucket = 0xFFFF;

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// The exact engine's template must be the blueprint's node for node (mc10.md §6: the blueprint builds its template
// from the same projection); anything else would lift rows onto the wrong nodes.
void check_parity(const ActionTree& exact, const ActionTree& tmpl) {
  if (exact.size() != tmpl.size())
    throw std::invalid_argument("the projected tree has " + std::to_string(exact.size()) +
                                " nodes, the blueprint's postflop template " + std::to_string(tmpl.size()));
  for (uint32_t n = 0; n < exact.size(); ++n) {
    const TreeNode& a = exact.node(n);
    const TreeNode& b = tmpl.node(n);
    if (a.kind != b.kind || a.street != b.street || a.player != b.player || a.num_children != b.num_children ||
        a.parent != b.parent || !(a.action == b.action) || a.commit != b.commit)
      throw std::invalid_argument("the projected tree differs from the blueprint's template at node " +
                                  std::to_string(n));
  }
}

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

// Buckets per board instance of one street (lazily, every hand of both players).
class Lift {
 public:
  Lift(const session::AbstractRootPolicy& pol, const Solver& s) : pol_(pol), s_(s) {
    for (int p = 0; p < 2; ++p) {
      combo_[size_t(p)].resize(size_t(s.num_hands(p)));
      for (int i = 0; i < s.num_hands(p); ++i) combo_[size_t(p)][size_t(i)] = combo_index(s.hands(p)[size_t(i)]);
    }
  }
  const std::vector<uint16_t>& buckets(Street st, int b) {
    auto& cache = cache_[size_t(street_index(st))];
    if (cache.size() <= size_t(b)) cache.resize(size_t(s_.layout().num_boards(st)));
    std::vector<uint16_t>& v = cache[size_t(b)];
    if (v.empty()) {
      const BoardInstance& bi = s_.layout().board(st, b);
      v.assign(kNumCombos, kNoBucket);
      pol_.board_buckets(std::span<const Card>(bi.cards.data(), bi.num_cards), v);
    }
    return v;
  }
  // The blueprint's strategy at template node `tn` for every hand of `p` on board `b` of street `st`, action-major
  // (k x num_hands), the row of each hand's bucket; uniform for a hand the board blocks.
  void strategy(uint32_t tn, Street st, int b, int p, std::vector<float>& out) {
    const int k = pol_.tree->node(tn).num_children;
    const int h = s_.num_hands(p);
    out.assign(size_t(k) * size_t(h), 0.f);
    const std::vector<uint16_t>& bk = buckets(st, b);
    for (int i = 0; i < h; ++i) {
      const uint16_t bu = bk[size_t(combo_[size_t(p)][size_t(i)])];
      if (bu == kNoBucket) {
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(h) + size_t(i)] = 1.f / float(k);
        continue;
      }
      const float* row = pol_.row(tn, bu);
      for (int a = 0; a < k; ++a) out[size_t(a) * size_t(h) + size_t(i)] = row[a];
    }
  }

 private:
  const session::AbstractRootPolicy& pol_;
  const Solver& s_;
  std::array<std::vector<int>, 2> combo_;
  std::array<std::vector<std::vector<uint16_t>>, 3> cache_;
};

// T1's walk over every node instance: the exact profile's reach, the reach-weighted L1 distance to the lifted
// strategy per street, and the lifted strategy written into the solver (after its exact row was read).
struct L1 {
  std::array<double, 3> num{}, den{};
};

class T1Walk {
 public:
  T1Walk(CpuSolver& s, Lift& lift) : s_(s), lift_(lift), t_(s.tree()) {
    for (int p = 0; p < 2; ++p) index_[size_t(p)] = hand_index_map(s.hands(p));
  }
  void run(L1& out) {
    std::array<std::vector<double>, 2> r;
    for (int p = 0; p < 2; ++p) r[size_t(p)].assign(s_.initial_weights(p).begin(), s_.initial_weights(p).end());
    visit(0, 0, r, 1.0, out);
  }

 private:
  // Sum of the opponent's reach over hands compatible with each of `p`'s hands (inclusion-exclusion).
  void compat(int p, const std::vector<double>& opp, std::vector<double>& out) const {
    const int o = 1 - p;
    std::array<double, 52> card{};
    double total = 0;
    const auto& oh = s_.hands(o);
    for (size_t j = 0; j < oh.size(); ++j) {
      total += opp[j];
      card[oh[j].c1] += opp[j];
      card[oh[j].c2] += opp[j];
    }
    const auto& ph = s_.hands(p);
    out.resize(ph.size());
    for (size_t i = 0; i < ph.size(); ++i) {
      const int16_t same = index_[size_t(o)][size_t(combo_index(ph[i]))];
      out[i] = total - card[ph[i].c1] - card[ph[i].c2] + (same >= 0 ? opp[size_t(same)] : 0.0);
    }
  }
  void visit(uint32_t n, int b, const std::array<std::vector<double>, 2>& r, double prob, L1& out) {
    const TreeNode& nd = t_.node(n);
    if (nd.kind == NodeKind::kFold || nd.kind == NodeKind::kShowdown) return;
    if (nd.kind == NodeKind::kChance) {
      const auto [first, last] = s_.layout().child_boards(nd.street, b);
      const ChanceOutcomes& oc = s_.layout().outcomes(nd.street, b);
      const Street next = Street(street_index(nd.street) + 1);
      std::vector<int> mult(oc.dealt.size(), 1);
      for (const IsoChild& c : oc.iso) ++mult[c.rep];
      const uint32_t child = t_.children(n)[0];
      for (int j = first; j < last; ++j) {
        const BoardInstance& bi = s_.layout().board(next, j);
        const CardMask dealt = card_bit(bi.cards[size_t(bi.num_cards) - 1]);
        std::array<std::vector<double>, 2> rc = r;
        for (int p = 0; p < 2; ++p)
          for (size_t i = 0; i < rc[size_t(p)].size(); ++i)
            if (s_.hands(p)[i].mask() & dealt) rc[size_t(p)][i] = 0;
        visit(child, j, rc, prob * double(mult[size_t(j - first)]) / double(oc.num_children()), out);
      }
      return;
    }
    const int p = nd.player, k = nd.num_children, h = s_.num_hands(p);
    const NodeRef at{n, b};
    std::vector<float> ex(size_t(k) * size_t(h)), bp;
    s_.average_strategy(at, ex.data());
    lift_.strategy(n, nd.street, b, p, bp);
    std::vector<double> opp;
    compat(p, r[size_t(1 - p)], opp);
    const size_t si = size_t(street_index(nd.street));
    for (int i = 0; i < h; ++i) {
      const double w = r[size_t(p)][size_t(i)] * opp[size_t(i)] * prob;
      if (!(w > 0)) continue;
      double d = 0;
      for (int a = 0; a < k; ++a) d += std::abs(double(bp[size_t(a) * size_t(h) + size_t(i)]) - ex[size_t(a) * size_t(h) + size_t(i)]);
      out.num[si] += w * d;
      out.den[si] += w;
    }
    s_.set_average_strategy(at, bp.data());
    const auto kids = t_.children(n);
    for (int a = 0; a < k; ++a) {
      std::array<std::vector<double>, 2> rc = r;
      for (int i = 0; i < h; ++i) rc[size_t(p)][size_t(i)] *= ex[size_t(a) * size_t(h) + size_t(i)];
      visit(kids[size_t(a)], b, rc, prob, out);
    }
  }

  CpuSolver& s_;
  Lift& lift_;
  const ActionTree& t_;
  std::array<HandIndexMap, 2> index_;
};

// T2: the map from a richer tree (extra bet sizes for the best responder `br`) to the blueprint's template.
struct RichMap {
  std::vector<int32_t> to_tmpl;                         // per rich node: template node, -1 = unmapped
  std::vector<std::array<int8_t, kMaxActions>> own;     // blueprint seat's decisions: template action -> rich action
  int64_t unmapped_decisions = 0;                       // blueprint seat's rich decisions without a template node
};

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

// Suit isomorphism solves one representative board per class and stands it in for the boards a suit swap carries
// onto it (isomorphism.hpp); T1 lifts the blueprint's rows onto the representatives only. That is valid only if the
// bucket map gives a swapped hand on the swapped board the bucket of the hand on the representative. Checks exactly
// the swaps the exact engine will use (next_card_outcomes on the spot's board and on each dealt turn, as the engine
// computes them), over every hand of both ranges. Returns "" when they all hold, else the first board that fails.
std::string iso_bucket_mismatch(const session::AbstractRootPolicy& pol, const spot::HuSpot& hs) {
  const int rbs = int(hs.board.size());
  if (rbs >= 5) return {};
  const std::array<std::vector<Hole>, 2> hands{hs.hands[0].hands, hs.hands[1].hands};
  const std::array<std::vector<float>, 2> weights{hs.hands[0].weights, hs.hands[1].weights};
  std::vector<int> combos;
  {
    std::vector<char> in(static_cast<size_t>(kNumCombos), 0);
    for (int p = 0; p < 2; ++p)
      for (const Hole& h : hands[size_t(p)]) in[size_t(combo_index(h))] = 1;
    for (int c = 0; c < kNumCombos; ++c)
      if (in[size_t(c)]) combos.push_back(c);
  }
  std::vector<uint16_t> vr(static_cast<size_t>(kNumCombos)), vc(static_cast<size_t>(kNumCombos));
  // Buckets on `rep` against buckets on `child` (= rep with suits a and b swapped), hand by hand.
  auto same = [&](const std::vector<Card>& rep, const std::vector<Card>& child, int a, int b) {
    pol.board_buckets(std::span<const Card>(rep.data(), rep.size()), vr);
    pol.board_buckets(std::span<const Card>(child.data(), child.size()), vc);
    auto sw = [&](Card c) {
      const int s = suit_of(c);
      return make_card(rank_of(c), s == a ? b : s == b ? a : s);
    };
    for (int c : combos) {
      if (vr[size_t(c)] == kNoBucket) continue;
      const Hole h = combo_hole(c);
      if (vc[size_t(combo_index(sw(h.c1), sw(h.c2)))] != vr[size_t(c)]) return false;
    }
    return true;
  };
  auto text = [](const std::vector<Card>& b) {
    std::string s;
    for (Card c : b) s += card_string(c);
    return s;
  };
  auto plus = [](std::vector<Card> b, Card c) {
    b.push_back(c);
    return b;
  };
  const ChanceOutcomes oc = next_card_outcomes(hs.board, hands, weights, true, rbs);
  for (const IsoChild& ic : oc.iso) {
    const Card r = oc.dealt[ic.rep];
    const int a = suit_of(r), b = suit_of(ic.card);
    const std::vector<Card> rb = plus(hs.board, r), cb = plus(hs.board, ic.card);
    if (!same(rb, cb, a, b)) return text(cb) + " against " + text(rb);
    if (rbs + 1 >= 5) continue;
    // Every river below the skipped card is its representative's river through the same swap.
    const CardMask used = mask_of(rb);
    for (int x = 0; x < 52; ++x) {
      if (used & card_bit(Card(x))) continue;
      const int sx = suit_of(Card(x));
      const Card y = make_card(rank_of(Card(x)), sx == a ? b : sx == b ? a : sx);
      if (!same(plus(rb, Card(x)), plus(cb, y), a, b)) return text(plus(cb, y)) + " against " + text(plus(rb, Card(x)));
    }
  }
  if (rbs + 1 < 5)
    for (const Card t : oc.dealt) {
      const std::vector<Card> tb = plus(hs.board, t);
      const ChanceOutcomes o2 = next_card_outcomes(tb, hands, weights, true, rbs);
      for (const IsoChild& ic : o2.iso) {
        const Card r = o2.dealt[ic.rep];
        const std::vector<Card> rb = plus(tb, r), cb = plus(tb, ic.card);
        if (!same(rb, cb, suit_of(r), suit_of(ic.card))) return text(cb) + " against " + text(rb);
      }
    }
  return {};
}

json vec2(const std::array<double, 2>& v) { return json::array({v[0], v[1]}); }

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

FlopEval evaluate_flop(const Projection& proj, const session::AbstractRootPolicy& pol, const FlopEvalQuery& q) {
  using clock = std::chrono::steady_clock;
  FlopEval out;
  const auto t_all = clock::now();
  const spot::HuSpot hs = spot::compile(proj.spot_json);
  ActionTree tree(hs.tree);
  check_parity(tree, *pol.tree);
  // Isomorphism only where the bucket map allows it (iso_bucket_mismatch); otherwise every board is solved.
  auto t0 = clock::now();
  std::string iso_mismatch;
  if (q.isomorphism) iso_mismatch = iso_bucket_mismatch(pol, hs);
  const double iso_check_s = q.isomorphism ? seconds_since(t0) : 0.0;
  CpuSolverOptions so;
  so.use_isomorphism = q.isomorphism && iso_mismatch.empty();
  so.num_threads = q.threads;
  t0 = clock::now();
  // Released after T3: T2's richer solvers need only the numbers copied out of it (peak memory = the larger arena).
  auto sp = std::make_unique<CpuSolver>(tree, hs.board, hs.hands, so);
  CpuSolver& s = *sp;
  const double build_s = seconds_since(t0);
  const uint64_t exact_bytes = s.memory_bytes();
  uint64_t peak_bytes = exact_bytes;
  const double pot = double(tree.config().starting_pot);  // engine chips
  const double bb = hs.bb / hs.chip_unit;                   // engine chips per big blind
  auto pct = [&](double chips) { return 100.0 * chips / pot; };
  auto mbb = [&](double chips) { return 1000.0 * chips / bb; };

  // ---- Exact solve
  t0 = clock::now();
  json trace = json::array();  // [iteration, seconds, pct], as gs.sol/2 provenance.trace
  double expl = s.exploitability_pct();
  trace.push_back({0, seconds_since(t0), expl});
  const uint32_t max_it = std::max<uint32_t>(1, q.max_iterations);
  while (s.iterations() < max_it && expl > q.target_pct) {
    const uint32_t step = std::min<uint32_t>(max_it - s.iterations(), std::clamp<uint32_t>(s.iterations() / 4, 5, 50));
    s.iterate(int(step));
    expl = s.exploitability_pct();
    trace.push_back({s.iterations(), seconds_since(t0), expl});
  }
  const double solve_s = seconds_since(t0);
  const std::array<double, 2> ex_br = s.best_response_values();
  const std::array<double, 2> ex_cur = s.current_values();
  const double ex_expl = s.exploitability();
  const RootValues ex_rv = s.root_values();

  // ---- T1: lift, distance, measure
  t0 = clock::now();
  Lift lift(pol, s);
  T1Walk walk(s, lift);
  L1 l1;
  walk.run(l1);
  const std::array<double, 2> bp_br = s.best_response_values();
  const std::array<double, 2> bp_cur = s.current_values();
  const double bp_expl = s.exploitability();
  const RootValues bp_rv = s.root_values();
  const double t1_s = seconds_since(t0);

  json rep;
  rep["schema"] = "gs.flop_eval/1";
  rep["units"] = {{"chips", "the projected spot's chip units"},
                  {"pct", "percent of the projected spot's starting pot"},
                  {"mbb", "thousandths of a big blind"},
                  {"bb", "big blinds"},
                  {"values", "chips relative to half the starting pot (the engine's best-response convention)"},
                  {"l1", "sum over actions of |blueprint - exact| (0 to 2), weighted by the reach of (hand, node) "
                         "under the exact profile"}};
  json src = json::parse(proj.derived_from_json.empty() ? "{}" : proj.derived_from_json);
  rep["source"] = src;
  rep["projection"] = {{"spot_key", proj.spot_key},
                       {"root_path", proj.root_path},
                       {"seats", proj.seat_ids},
                       {"pot", proj.pot},
                       {"stack", proj.stack},
                       {"combos", proj.combos},
                       {"hands", {s.num_hands(0), s.num_hands(1)}},
                       {"nodes", tree.size()},
                       {"isomorphism", so.use_isomorphism},
                       {"isomorphism_requested", q.isomorphism},
                       {"buckets_suit_invariant", q.isomorphism ? json(iso_mismatch.empty()) : json(nullptr)},
                       {"iso_check_s", iso_check_s},
                       {"abstraction", pol.fingerprint},
                       {"buckets", {pol.buckets[0], pol.buckets[1], pol.buckets[2]}},
                       {"memory_bytes", exact_bytes}};
  if (!iso_mismatch.empty())
    rep["projection"]["isomorphism_note"] =
        "off: the bucket map is not invariant under the suit swaps isomorphism uses (" + iso_mismatch + ")";
  rep["exact"] = {{"iterations", s.iterations()},
                  {"target_pct", q.target_pct},
                  {"exploitability_chips", ex_expl},
                  {"exploitability_pct", pct(ex_expl)},
                  {"exploitability_mbb", mbb(ex_expl)},
                  {"br", vec2(ex_br)},
                  {"value", vec2(ex_cur)},
                  {"game_value", vec2(ex_rv.game_value)},
                  {"trace", trace},
                  {"build_s", build_s},
                  {"solve_s", solve_s}};
  json t1;
  t1["exploitability_chips"] = bp_expl;
  t1["exploitability_pct"] = pct(bp_expl);
  t1["exploitability_mbb"] = mbb(bp_expl);
  t1["br"] = vec2(bp_br);
  t1["value"] = vec2(bp_cur);
  t1["game_value"] = vec2(bp_rv.game_value);
  // Each seat's gain from deviating to a best response against the blueprint's other seat, and its best response
  // against the exact solve's value (how far below the equilibrium value the blueprint's other seat lets it go).
  json gain = json::array(), gain_pct = json::array(), vs = json::array(), vdiff = json::array();
  for (int p = 0; p < 2; ++p) {
    gain.push_back(bp_br[size_t(p)] - bp_cur[size_t(p)]);
    gain_pct.push_back(pct(bp_br[size_t(p)] - bp_cur[size_t(p)]));
    vs.push_back(pct(bp_br[size_t(p)] - ex_cur[size_t(p)]));
    vdiff.push_back(bp_cur[size_t(p)] - ex_cur[size_t(p)]);
  }
  t1["gain_chips"] = gain;
  t1["gain_pct"] = gain_pct;
  t1["br_vs_exact_pct"] = vs;
  t1["value_diff_chips"] = vdiff;
  json l1j = json::object();
  double num = 0, den = 0;
  const char* names[3] = {"flop", "turn", "river"};
  for (int st = 0; st < 3; ++st) {
    if (l1.den[size_t(st)] > 0) l1j[names[st]] = l1.num[size_t(st)] / l1.den[size_t(st)];
    num += l1.num[size_t(st)];
    den += l1.den[size_t(st)];
  }
  l1j["all"] = den > 0 ? num / den : 0.0;
  t1["l1"] = l1j;
  t1["seconds"] = t1_s;
  rep["t1"] = t1;

  // ---- T3: per hand class, the root EV of each seat under the blueprint's strategy against the exact one. Weights:
  // each hand's range weight times the opponent's compatible weight (the engine's normalized weights).
  json t3 = json::array();
  for (int p = 0; p < 2; ++p) {
    const auto& hp = s.hands(p);
    const auto& wp = s.initial_weights(p);
    const auto& ho = s.hands(1 - p);
    const auto& wo = s.initial_weights(1 - p);
    std::array<double, 52> card{};
    double tot = 0;
    const HandIndexMap io = hand_index_map(ho);
    for (size_t j = 0; j < ho.size(); ++j) {
      tot += wo[j];
      card[ho[j].c1] += wo[j];
      card[ho[j].c2] += wo[j];
    }
    std::vector<double> w(169), ee(169), eb(169), combos(169);
    for (size_t i = 0; i < hp.size(); ++i) {
      const int16_t same = io[size_t(combo_index(hp[i]))];
      const double nw = double(wp[i]) * (tot - card[hp[i].c1] - card[hp[i].c2] + (same >= 0 ? wo[size_t(same)] : 0.0));
      const int c = hand_class_of_combo(combo_index(hp[i]));
      w[size_t(c)] += nw;
      combos[size_t(c)] += wp[i];
      ee[size_t(c)] += nw * ex_rv.ev[size_t(p)][i];
      eb[size_t(c)] += nw * bp_rv.ev[size_t(p)][i];
    }
    double wsum = 0, bias = 0, abs_bias = 0, worst = 0;
    std::string worst_cls;
    json classes = json::array();
    for (int c = 0; c < 169; ++c) {
      if (!(w[size_t(c)] > 0)) continue;
      const double e = ee[size_t(c)] / w[size_t(c)], b = eb[size_t(c)] / w[size_t(c)], d = (b - e) / bb;
      classes.push_back({{"class", hand_class_name(c)},
                         {"combos", combos[size_t(c)]},
                         {"ev_exact_bb", e / bb},
                         {"ev_blueprint_bb", b / bb},
                         {"diff_bb", d}});
      wsum += w[size_t(c)];
      bias += w[size_t(c)] * d;
      abs_bias += w[size_t(c)] * std::abs(d);
      if (std::abs(d) > std::abs(worst)) {
        worst = d;
        worst_cls = hand_class_name(c);
      }
    }
    t3.push_back({{"seat", proj.seat_ids.size() > size_t(p) ? proj.seat_ids[size_t(p)] : std::string()},
                  {"mean_diff_bb", wsum > 0 ? bias / wsum : 0.0},
                  {"mean_abs_diff_bb", wsum > 0 ? abs_bias / wsum : 0.0},
                  {"max_abs_diff_bb", std::abs(worst)},
                  {"max_class", worst_cls},
                  {"classes", classes}});
  }
  rep["t3"] = {{"seats", t3},
               {"preflop_shift", nullptr},
               {"note", "per-class root EVs only; the preflop re-solve with exact flop values is not part of MC11"}};
  sp.reset();  // T2 below uses bp_br and ex_cur only

  // ---- T2: a richer best responder per seat.
  if (!q.t2_sizes.empty()) {
    t0 = clock::now();
    json t2;
    t2["sizes"] = q.t2_sizes;
    t2["translation"] = "pseudo-harmonic, rounded to the likelier size";
    json br = json::array(), gvt1 = json::array(), vse = json::array(), unm = json::array(), nodes = json::array(),
         mem = json::array(), kept = json::array();
    try {
      for (int p = 0; p < 2; ++p) {
        std::vector<std::string> not_extended;
        const spot::HuSpot rs = spot::compile(richer_spot(proj.spot_json, p, q.t2_sizes, &not_extended));
        ActionTree rt(rs.tree);
        const RichMap m = map_rich(rt, *pol.tree, p);
        CpuSolverOptions ro = so;
        CpuSolver r(rt, rs.board, rs.hands, ro);
        mem.push_back(r.memory_bytes());
        kept.push_back(not_extended);
        peak_bytes = std::max<uint64_t>(peak_bytes, (sp ? sp->memory_bytes() : 0) + r.memory_bytes());
        Lift rl(pol, r);
        std::vector<float> row, bpr;
        for (const NodeRef& at : r.decision_instances()) {
          const TreeNode& nd = rt.node(at.node);
          const int k = nd.num_children, h = r.num_hands(nd.player);
          row.assign(size_t(k) * size_t(h), 1.f / float(k));
          const int32_t tn = m.to_tmpl[at.node];
          if (nd.player != p && tn >= 0) {
            rl.strategy(uint32_t(tn), nd.street, at.board, nd.player, bpr);
            std::fill(row.begin(), row.end(), 0.f);
            const int kt = pol.tree->node(uint32_t(tn)).num_children;
            for (int j = 0; j < kt; ++j) {
              const int a = m.own[at.node][size_t(j)];
              if (a < 0) continue;
              for (int i = 0; i < h; ++i) row[size_t(a) * size_t(h) + size_t(i)] += bpr[size_t(j) * size_t(h) + size_t(i)];
            }
          }
          r.set_average_strategy(at, row.data());
        }
        const double b = r.best_response_values()[size_t(p)];
        br.push_back(b);
        gvt1.push_back(pct(b - bp_br[size_t(p)]));
        vse.push_back(pct(b - ex_cur[size_t(p)]));
        unm.push_back(m.unmapped_decisions);
        nodes.push_back(rt.size());
      }
      t2["br"] = br;
      t2["gain_vs_t1_pct"] = gvt1;
      t2["br_vs_exact_pct"] = vse;
      t2["unmapped_decisions"] = unm;
      t2["nodes"] = nodes;
      t2["memory_bytes"] = mem;
      t2["not_extended"] = kept;
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& e) {
      t2["error"] = e.what();
    }
    t2["seconds"] = seconds_since(t0);
    rep["t2"] = t2;
  } else {
    rep["t2"] = nullptr;
  }
  rep["peak_memory_bytes"] = peak_bytes;  // the largest sum of solver arenas alive at once
  rep["seconds"] = seconds_since(t_all);
  out.report_json = rep.dump();
  out.exact_exploitability_pct = pct(ex_expl);
  out.blueprint_exploitability_pct = pct(bp_expl);
  return out;
}

}  // namespace gs::api::detail
