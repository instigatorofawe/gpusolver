// PL6 (docs/design/pl6.md §4-§5): query_hands against brute-force aggregation (G1), the range-level invariant
// on an OmahaSolver node (G2), the PLO filter grammar (G3), the per-board cache bound (G4).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "test_framework.hpp"

using namespace gs;
using gs::api::HandTableField;
using gs::api::HandTablePage;
using gs::api::HandTableQuery;

namespace {

std::vector<Card> board_of(const char* s) {
  std::vector<Card> b;
  for (size_t i = 0; s[i] && s[i + 1]; i += 2) b.push_back(*parse_card(std::string_view(s + i, 2)));
  return b;
}

CardMask mask_of_cards(const std::vector<Card>& b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

bool rel_close(double a, double b, double tol) {
  return std::fabs(a - b) <= tol * std::max({1.0, std::fabs(a), std::fabs(b)});
}

// A synthetic node: n random hands (some touching the board), random reach (some 0), strategy, EV, equity,
// action EV, matchups.
struct Synth {
  Variant variant = Variant::kPlo4;
  std::vector<Card> board;
  HandSet hs;
  std::vector<float> reach, matchups, strategy, ev, equity, action_ev;
  gs::api::StringVec actions{"X", "B50", "B100"};
  HandQueryView view() const {
    HandQueryView v;
    v.variant = variant;
    v.board = board;
    v.hands = &hs;
    v.reach = reach;
    v.matchups = matchups;
    v.actions = actions;
    v.strategy = strategy;
    v.ev = ev;
    v.equity = equity;
    v.action_ev = action_ev;
    v.pot = 100;
    return v;
  }
};

Synth make_synth(Variant var, const char* board, int n, uint64_t seed) {
  Synth s;
  s.variant = var;
  s.board = board_of(board);
  const int k = hole_cards(var);
  std::mt19937_64 rng(seed);
  std::vector<HoleCards> hands;
  std::vector<float> w;
  std::uniform_int_distribution<int> card(0, 51);
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<HandIndex> seen;
  const HandSpace space(k);
  while (int(hands.size()) < n) {
    std::vector<Card> c;
    CardMask m = 0;
    while (int(c.size()) < k) {
      const Card x = Card(card(rng));
      if (!(m & card_bit(x))) c.push_back(x), m |= card_bit(x);
    }
    const auto h = make_hole_cards(c);
    const HandIndex id = space.index(*h);
    if (std::find(seen.begin(), seen.end(), id) != seen.end()) continue;
    seen.push_back(id);
    hands.push_back(*h);
    w.push_back(u(rng));
  }
  s.hs = make_hand_set(k, hands, w);
  const size_t m = size_t(s.hs.size()), na = s.actions.size();
  const CardMask bm = mask_of_cards(s.board);
  std::uniform_real_distribution<float> u01(0.f, 1.f);
  s.reach.resize(m), s.matchups.resize(m), s.ev.resize(m), s.equity.resize(m);
  s.strategy.resize(na * m), s.action_ev.resize(na * m);
  for (size_t i = 0; i < m; ++i) {
    s.reach[i] = (s.hs.masks[i] & bm) || u01(rng) < 0.1f ? 0.f : s.hs.weights[i] * u01(rng);
    s.matchups[i] = 0.5f + 100 * u01(rng);
    s.ev[i] = 100 * u01(rng) - 20;
    s.equity[i] = u01(rng);
    float sum = 0;
    for (size_t a = 0; a < na; ++a) sum += s.strategy[a * m + i] = u01(rng) + 0.01f;
    for (size_t a = 0; a < na; ++a) s.strategy[a * m + i] /= sum, s.action_ev[a * m + i] = 80 * u01(rng) - 10;
  }
  return s;
}

// Independent group ordinal of hand i for a key (pl6.md §2.3).
uint64_t brute_ordinal(const std::string& key, const Synth& s, size_t i, const OmahaBoardClassifier& cl) {
  const HoleCards& h = s.hs.cards[i];
  const HandShape sh = hand_shape(h);
  if (key == "pair") return uint64_t(sh.pair);
  if (key == "high") return sh.high;
  if (key == "top2") return uint64_t(sh.high) * 13 + sh.second;
  if (key == "suits") return uint64_t(sh.suits);
  if (key == "iso") return preflop_class(h);
  if (key == "hand") return s.hs.ids[i];
  const PloHandCategory c = cl.classify(h);
  if (key == "made") return c.made;
  if (key == "draw") return uint64_t(plo_draw_class_of(c.draws));
  // iso_board
  const RoundIndexer ix(RoundSpec{uint8_t(h.k), uint8_t(s.board.size())});
  std::vector<Card> cards(h.c.begin(), h.c.begin() + h.k);
  cards.insert(cards.end(), s.board.begin(), s.board.end());
  return ix.index(cards);
}

struct BruteRow {
  uint32_t hands = 0;
  double combos = 0, reach = 0, w = 0, wev = 0, weq = 0;
  std::vector<double> rs, ws, wsa;
};

// Brute-force rows by ordinal, over present hands passing `keep`.
template <class Keep>
std::map<uint64_t, BruteRow> brute(const Synth& s, const std::string& key, Keep&& keep) {
  const OmahaBoardClassifier cl(s.board);
  const CardMask bm = mask_of_cards(s.board);
  const size_t m = size_t(s.hs.size()), na = s.actions.size();
  std::map<uint64_t, BruteRow> out;
  for (size_t i = 0; i < m; ++i) {
    if ((s.hs.masks[i] & bm) || s.reach[i] <= 0 || !keep(i)) continue;
    BruteRow& r = out[brute_ordinal(key, s, i, cl)];
    if (r.rs.empty()) r.rs.assign(na, 0), r.ws.assign(na, 0), r.wsa.assign(na, 0);
    const double re = s.reach[i], w = re * s.matchups[i];
    ++r.hands;
    r.combos += s.hs.weights[i];
    r.reach += re;
    r.w += w;
    r.wev += w * s.ev[i];
    r.weq += w * s.equity[i];
    for (size_t a = 0; a < na; ++a) {
      r.rs[a] += re * s.strategy[a * m + i];
      r.ws[a] += w * s.strategy[a * m + i];
      r.wsa[a] += w * s.strategy[a * m + i] * s.action_ev[a * m + i];
    }
  }
  return out;
}

constexpr uint32_t kAllFields = 31;

// Every row of a query (one page of up to 5,000).
HandTablePage all_rows(const HandQueryView& v, HandTableQuery q, HandQueryCache& c) {
  q.offset = 0;
  q.limit = 5000;
  return query_hands(v, q, c);
}

bool rows_match(const HandTablePage& p, const std::map<uint64_t, BruteRow>& b, double pot) {
  if (!p.status.ok() || p.total_rows != b.size() || p.rows.size() != b.size()) return false;
  for (const auto& r : p.rows) {
    const auto it = b.find(r.order);
    if (it == b.end()) return false;
    const BruteRow& x = it->second;
    if (r.hands != x.hands || !rel_close(r.combos, x.combos, 1e-9) || !rel_close(r.reach, x.reach, 1e-9))
      return false;
    const double ev = x.wev / x.w, eq = x.weq / x.w;
    if (!rel_close(r.ev, ev, 1e-9) || !rel_close(r.equity, eq, 1e-9) ||
        !rel_close(r.eqr, ev / (eq * pot), 1e-9))
      return false;
    for (size_t a = 0; a < x.rs.size(); ++a) {
      if (!rel_close(r.freq[a], x.reach > 0 ? x.rs[a] / x.reach : 0, 1e-9)) return false;
      if (!rel_close(r.action_ev[a], x.ws[a] > 0 ? x.wsa[a] / x.ws[a] : 0, 1e-9)) return false;
    }
  }
  return true;
}

}  // namespace

// G1: every group key on flop, turn and river boards equals the brute force; totals equal the sum of the
// rows.
TEST(plo_query_vs_brute_force) {
  HandQueryCache cache;
  for (const char* board : {"Kh9h4c", "Kh9h4c2d", "Kh9h4c2d7h"}) {
    const Synth s = make_synth(Variant::kPlo4, board, 3000, 11);
    const HandQueryView v = s.view();
    for (const char* key : {"pair", "high", "top2", "suits", "iso", "made", "draw", "iso_board", "hand"}) {
      HandTableQuery q;
      q.group_by = {key};
      q.fields = kAllFields;
      const HandTablePage p = all_rows(v, q, cache);
      const auto b = brute(s, key, [](size_t) { return true; });
      CHECK(rows_match(p, b, 100));
      // Totals.
      uint32_t hands = 0;
      double reach = 0;
      for (const auto& r : p.rows) hands += r.hands, reach += r.reach;
      CHECK_EQ(p.totals.hands, hands);
      CHECK(rel_close(p.totals.reach, reach, 1e-9));
      CHECK_EQ(p.available, kAllFields);
      CHECK(p.actions == s.actions);
      for (const auto& r : p.rows) CHECK(r.key.rfind(std::string(key) + ":", 0) == 0);
    }
  }
}

// Rows of one level per hand when group_by is empty; leaf flags; labels.
TEST(plo_query_rows_keys_labels) {
  HandQueryCache cache;
  const Synth s = make_synth(Variant::kPlo4, "Ks9h4c", 400, 3);
  const HandQueryView v = s.view();
  HandTableQuery q;
  q.sort_key = "label";
  q.descending = false;
  const HandTablePage p = all_rows(v, q, cache);
  CHECK(p.status.ok());
  bool asc = true;
  for (size_t i = 0; i < p.rows.size(); ++i) {
    CHECK(p.rows[i].leaf);
    CHECK(p.rows[i].key == "hand:" + std::to_string(p.rows[i].order));
    CHECK(*parse_hole_cards(p.rows[i].label) == colex_hand(HandIndex(p.rows[i].order), 4));
    if (i) asc = asc && p.rows[i - 1].order < p.rows[i].order;
  }
  CHECK(asc);
  // iso labels are PL2 patterns that match exactly the class.
  q.group_by = {"iso"};
  const HandTablePage pi = all_rows(v, q, cache);
  CHECK(pi.status.ok());
  for (size_t i = 0; i < std::min<size_t>(pi.rows.size(), 12); ++i) {
    const auto& r = pi.rows[i];
    CHECK(!r.leaf);
    const PloRangeExpr e = PloRangeExpr::parse(r.label, 4);
    std::vector<float> w(270725);
    const PloRangeStats st = e.evaluate(w);
    CHECK_EQ(st.hands, uint64_t(preflop_class_sizes(4)[r.order]));
    for (size_t h = 0; h < w.size(); ++h)
      if (w[h] > 0 && preflop_class(colex_hand(HandIndex(h), 4)) != r.order) {
        CHECK(false);
        break;
      }
  }
  // Fixed labels.
  q.group_by = {"pair"};
  for (const auto& r : all_rows(v, q, cache).rows) {
    if (r.key == "pair:one_pair") CHECK(r.label == "One pair");
    if (r.key == "pair:no_pair") CHECK(r.label == "No pair");
  }
  q.group_by = {"top2"};
  for (const auto& r : all_rows(v, q, cache).rows) CHECK(r.key == "top2:" + r.label && r.label.size() == 2);
  q.group_by = {"made"};
  for (const auto& r : all_rows(v, q, cache).rows)
    CHECK(r.label == plo_made_defs()[r.order].label &&
          r.key == "made:" + std::string(plo_made_defs()[r.order].key));
}

// Sorting, ties and paging: pages concatenate to the full sorted list; partial sort equals full sort.
TEST(plo_query_sort_and_pages) {
  HandQueryCache cache;
  const Synth s = make_synth(Variant::kPlo4, "Kh9h4c2d", 2500, 5);
  const HandQueryView v = s.view();
  for (const char* key : {"iso", "hand", "top2"}) {
    for (const char* sk :
         {"reach", "label", "hands", "combos", "freq:1", "ev", "action_ev:2", "equity", "eqr"}) {
      for (const bool desc : {true, false}) {
        HandTableQuery q;
        q.group_by = {key};
        q.sort_key = sk;
        q.descending = desc;
        q.fields = kAllFields;
        const HandTablePage full = all_rows(v, q, cache);
        CHECK(full.status.ok());
        // Order: primary value then `order` ascending.
        auto value = [&](const gs::api::HandTableRow& r) -> double {
          const std::string k = sk;
          if (k == "reach") return r.reach;
          if (k == "hands") return r.hands;
          if (k == "combos") return r.combos;
          if (k == "freq:1") return r.freq[1];
          if (k == "ev") return r.ev;
          if (k == "action_ev:2") return r.action_ev[2];
          if (k == "equity") return r.equity;
          if (k == "eqr") return r.eqr;
          return 0;
        };
        bool sorted = true;
        for (size_t i = 1; i < full.rows.size(); ++i) {
          const auto &a = full.rows[i - 1], &b = full.rows[i];
          if (std::string(sk) == "label") {
            sorted = sorted && (desc ? a.order > b.order : a.order < b.order);
          } else {
            const double x = value(a), y = value(b);
            sorted = sorted && (x != y ? (desc ? x > y : x < y) : a.order < b.order);
          }
        }
        CHECK(sorted);
        // Pages of 7 (partial sorts) reproduce the order.
        std::vector<std::string> keys;
        for (uint32_t off = 0; off < std::min<uint64_t>(full.total_rows, 70); off += 7) {
          q.offset = off;
          q.limit = 7;
          const HandTablePage p = query_hands(v, q, cache);
          CHECK(p.total_rows == full.total_rows);
          for (const auto& r : p.rows) keys.push_back(r.key);
        }
        for (size_t i = 0; i < keys.size(); ++i) CHECK(keys[i] == full.rows[i].key);
      }
    }
  }
  // Past the end: an empty page with the total.
  HandTableQuery q;
  q.group_by = {"pair"};
  q.offset = 100;
  const HandTablePage p = query_hands(v, q, cache);
  CHECK(p.status.ok() && p.rows.empty() && p.total_rows > 0);
}

// Drill-down: a row's key as `within` gives its hands grouped by the next key; keys extend the parent's.
TEST(plo_query_within_chain) {
  HandQueryCache cache;
  const Synth s = make_synth(Variant::kPlo4, "Ts9s4c", 3000, 8);
  const HandQueryView v = s.view();
  HandTableQuery q;
  q.group_by = {"made", "draw", "suits", "iso"};
  q.fields = kAllFields;
  const HandTablePage top = all_rows(v, q, cache);
  CHECK(top.status.ok() && !top.rows.empty());
  for (const auto& r : top.rows) {
    HandTableQuery q2 = q;
    q2.group_by = {"draw", "suits", "iso"};
    q2.within = r.key;
    const HandTablePage p2 = all_rows(v, q2, cache);
    CHECK(p2.status.ok());
    uint32_t hands = 0;
    for (const auto& c : p2.rows) {
      hands += c.hands;
      CHECK(c.key.rfind(r.key + "/draw:", 0) == 0);
    }
    CHECK_EQ(hands, r.hands);
    CHECK_EQ(p2.totals.hands, r.hands);
    CHECK(rel_close(p2.totals.ev, r.ev, 1e-9) && rel_close(p2.totals.reach, r.reach, 1e-9));
    // One more level against the brute force.
    const auto& c0 = p2.rows.front();
    HandTableQuery q3 = q;
    q3.group_by = {"suits"};
    q3.within = c0.key;
    const HandTablePage p3 = all_rows(v, q3, cache);
    const OmahaBoardClassifier cl(s.board);
    const uint64_t made = r.order, draw = c0.order;
    const auto b = brute(s, "suits", [&](size_t i) {
      return brute_ordinal("made", s, i, cl) == made && brute_ordinal("draw", s, i, cl) == draw;
    });
    CHECK(rows_match(p3, b, 100));
  }
  // A within for a group with no hands left: kNotFound; malformed ones: kInvalidArgument.
  q.group_by = {"iso"};
  q.within = "made:straight_flush";
  CHECK(query_hands(v, q, cache).status.code == gs::api::Code::kNotFound);
  for (const char* bad : {"made", "made:nope", "foo:1", "top2:KA", "high:AK", "pair:one_pair/", "hand:x"}) {
    q.within = bad;
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.code == gs::api::Code::kInvalidArgument && p.status.location == "within");
  }
}

TEST(plo_query_errors) {
  HandQueryCache cache;
  const Synth s = make_synth(Variant::kPlo4, "Ts9s4c", 200, 9);
  const HandQueryView v = s.view();
  HandTableQuery q;
  q.group_by = {"pair", "bogus"};
  HandTablePage p = query_hands(v, q, cache);
  CHECK(p.status.code == gs::api::Code::kInvalidArgument && p.status.location == "group_by/1");
  q.group_by = {};
  for (const char* sk : {"x", "freq:3", "freq:", "action_ev:9", "freq:-1"}) {
    q.sort_key = sk;
    p = query_hands(v, q, cache);
    CHECK(p.status.code == gs::api::Code::kInvalidArgument && p.status.location == "sort_key");
  }
  q.sort_key = "reach";
  for (const uint32_t lim : {0u, 5001u}) {
    q.limit = lim;
    p = query_hands(v, q, cache);
    CHECK(p.status.code == gs::api::Code::kInvalidArgument && p.status.location == "limit");
  }
  q.limit = 200;
  q.filter = "{AKs}";
  p = query_hands(v, q, cache);
  CHECK(p.status.code == gs::api::Code::kParseError && p.status.location == "1");
  q.filter.clear();
  // A view whose arrays do not match its list.
  HandQueryView bad = v;
  bad.reach = std::span<const float>(s.reach.data(), s.reach.size() - 1);
  CHECK(query_hands(bad, HandTableQuery{}, cache).status.code == gs::api::Code::kInvalidArgument);
  // No strategy: freq not available, rows carry no freq.
  HandQueryView nos = v;
  nos.strategy = {};
  nos.actions = {};
  nos.action_ev = {};
  q.fields = kAllFields;
  p = query_hands(nos, q, cache);
  CHECK(p.status.ok() && p.available == uint32_t(HandTableField::kEv) + uint32_t(HandTableField::kEquity) +
                                            uint32_t(HandTableField::kEqr));
  CHECK(p.actions.empty() && p.rows.front().freq.empty());
  // Fields not asked: no arrays.
  q.fields = 0;
  p = query_hands(v, q, cache);
  CHECK(p.status.ok() && p.available == 0 && p.rows.front().freq.empty() && p.rows.front().ev == 0);
}

// G3: the filter grammar against PloRangeExpr and the classifier.
TEST(plo_query_filters) {
  HandQueryCache cache;
  const Synth s = make_synth(Variant::kPlo4, "Ts9s4c8d", 4000, 12);
  const HandQueryView v = s.view();
  const OmahaBoardClassifier cl(s.board);
  auto check = [&](const std::string& filter, auto&& pred) {
    HandTableQuery q;
    q.group_by = {"pair"};
    q.filter = filter;
    q.fields = kAllFields;
    const HandTablePage p = all_rows(v, q, cache);
    CHECK(p.status.ok());
    if (!p.status.ok()) std::printf("  filter %s: %s\n", filter.c_str(), p.status.message.c_str());
    CHECK(rows_match(p, brute(s, "pair", pred), 100));
  };
  const PloRangeExpr aa = PloRangeExpr::parse("AA**:$ds", 4), kk = PloRangeExpr::parse("KK**,QQ**", 4);
  check("AA**:$ds", [&](size_t i) { return aa.match(s.hs.cards[i]) > 0; });
  check("  AA**:$ds ", [&](size_t i) { return aa.match(s.hs.cards[i]) > 0; });
  check("{AA**:$ds} || {KK**,QQ**}",
        [&](size_t i) { return aa.match(s.hs.cards[i]) > 0 || kk.match(s.hs.cards[i]) > 0; });
  check("made:straight",
        [&](size_t i) { return cl.classify(s.hs.cards[i]).made == uint8_t(PloMade::kStraight); });
  check("straight || nut_straight", [&](size_t i) {
    const uint8_t m = cl.classify(s.hs.cards[i]).made;
    return m == uint8_t(PloMade::kStraight) || m == uint8_t(PloMade::kNutStraight);
  });
  check("flush_draw", [&](size_t i) {
    return plo_draw_class_of(cl.classify(s.hs.cards[i]).draws) == PloDrawClass::kFlushDraw;
  });
  const PloRangeExpr aa_any = PloRangeExpr::parse("AA**", 4);
  check("flag:flush_draw && !{AA**}", [&](size_t i) {
    return (cl.classify(s.hs.cards[i]).draws & kPloFlushDraw) && aa_any.match(s.hs.cards[i]) <= 0;
  });
  check("wrap && (KK** || {QQ**})", [&](size_t i) {
    return plo_draw_class_of(cl.classify(s.hs.cards[i]).draws) == PloDrawClass::kWrap &&
           kk.match(s.hs.cards[i]) > 0;
  });
  check("eq >= 50 && ev < 10",
        [&](size_t i) { return 100.0 * s.equity[i] >= 50 && 100.0 * s.ev[i] / 100 < 10; });
  check("!(eq > 25)", [&](size_t i) { return !(100.0 * s.equity[i] > 25); });
  check("AA@0", [&](size_t) { return false; });  // weight 0 selects nothing: the top level is just empty
  // Cached filter bits give the same answer the second time.
  check("made:straight",
        [&](size_t i) { return cl.classify(s.hs.cards[i]).made == uint8_t(PloMade::kStraight); });
  // A value term on a view without those values is refused, not silently false (nor its negation true).
  HandQueryView nv = v;
  nv.equity = {};
  HandTableQuery q;
  q.group_by = {"pair"};
  for (const char* f : {"eq > 50", "!(eq > 50)", "made:straight || eq >= 0"}) {
    q.filter = f;
    const HandTablePage p = query_hands(nv, q, cache);
    CHECK(p.status.code == gs::api::Code::kUnsupported && p.status.location == "filter" && p.rows.empty());
  }
  q.filter = "ev < 10";
  CHECK(query_hands(nv, q, cache).status.ok());  // EV is there
  nv.ev = {};
  CHECK(query_hands(nv, q, cache).status.code == gs::api::Code::kUnsupported);
  nv = v;
  nv.pot = 0;  // ev is in % of the pot
  CHECK(query_hands(nv, q, cache).status.code == gs::api::Code::kUnsupported);
  q.filter = "made:straight";
  nv.ev = {}, nv.equity = {};
  CHECK(query_hands(nv, q, cache).status.ok());
}

TEST(plo_query_filter_check) {
  using gs::api::Code;
  auto c = [](const std::string& t) { return check_hand_filter(4, t); };
  // Whole-box PL2 detection (plo_ui.md §6.1).
  CHECK(c("AA**:$ds").whole_pl2 && c("AA**:$ds").normalized == "AA**:$ds");
  CHECK(c("(AA,KK)!AAA*").whole_pl2);
  CHECK(c("15%").whole_pl2);
  CHECK(!c("AA** && top_set").whole_pl2);
  CHECK(!c("top_set").whole_pl2 && c("top_set").normalized == "made:top_set" && c("top_set").reads == 1);
  CHECK(!c("{AA**}").whole_pl2 && c("{AA**}").normalized == "{AA**}" && c("{AA**}").reads == 0);
  CHECK(!c("eq > 50").whole_pl2 && c("eq > 50").reads == 2);
  CHECK(c("ev <= -5").reads == 4 && c("ev <= -5").normalized == "ev <= -5");
  CHECK(c("").status.ok() && c("").normalized.empty());
  CHECK(c("set || (wrap && !{AA})").normalized == "made:set || draw:wrap && !{AA**}");
  CHECK(c("(set || wrap) && {AA}").normalized == "(made:set || draw:wrap) && {AA**}");
  // Errors with byte offsets into the whole text.
  auto err = [&](const std::string& t, int off) {
    const auto r = c(t);
    const bool ok = r.status.code == Code::kParseError && r.status.location == std::to_string(off) &&
                    r.diagnostics.size() == 1 && r.diagnostics[0].offset == off &&
                    r.diagnostics[0].severity == 2;
    if (!ok)
      std::printf("  '%s': %s at %s\n", t.c_str(), r.status.message.c_str(), r.status.location.c_str());
    return ok;
  };
  CHECK(err("AKs", 0));
  CHECK(err("set && {AA**,AKs}", 13));
  CHECK(err("made:foo", 5));
  CHECK(err("set && {AA", 7));
  CHECK(c("set && \"TRASH\"").status.ok() && c("set && \"TRASH\"").normalized == "made:set && \"TRASH\"");
  CHECK(err("set && \"\"", 7));
  CHECK(err("set && AKs", 7));
  CHECK(err("set && (wrap", 12));
  CHECK(err("set wrap", 4));
  CHECK(err("eq > x", 5));
  CHECK(err("{AA**,KK**}:$ds && set", 11));
  CHECK(err("set && {}", 7));
  // PL2 warnings come through with shifted offsets.
  const auto w = c("set && {AA@0.5}");
  CHECK(w.status.ok() && !w.diagnostics.empty() && w.diagnostics[0].severity == 1 &&
        w.diagnostics[0].offset >= 8);
}

// G4: the cache stays under its bound; evicted entries in use stay valid; results do not depend on hits.
TEST(plo_query_cache_bound) {
  const Synth s = make_synth(Variant::kPlo4, "Ts9s4c", 6000, 21);
  HandQueryCache big;
  HandQueryCache small(60 * 1024);  // about two board entries of this list
  HandTableQuery q;
  q.group_by = {"made"};
  q.fields = kAllFields;
  std::mt19937_64 rng(4);
  std::vector<std::string> boards = {"Ts9s4c", "Kh7d2c", "AsKsQs", "8h8d3c", "Jc9c2h", "6s5s4h", "Qd7c7h"};
  for (int round = 0; round < 3; ++round) {
    for (const auto& b : boards) {
      Synth t = s;
      t.board = board_of(b.c_str());
      const CardMask bm = mask_of_cards(t.board);
      for (size_t i = 0; i < t.reach.size(); ++i)
        if (t.hs.masks[i] & bm) t.reach[i] = 0;
      const HandTablePage a = all_rows(t.view(), q, big), c = all_rows(t.view(), q, small);
      CHECK(a.status.ok() && c.status.ok() && a.total_rows == c.total_rows);
      for (size_t i = 0; i < a.rows.size(); ++i)
        CHECK(a.rows[i].key == c.rows[i].key && a.rows[i].hands == c.rows[i].hands &&
              a.rows[i].ev == c.rows[i].ev);
      CHECK(small.bytes() <= small.max_bytes());
    }
  }
  CHECK(big.hits() > 0);
  CHECK(small.entries() < big.entries());
  // An entry larger than the bound is used, not kept.
  HandQueryCache tiny(1024);
  CHECK(all_rows(s.view(), q, tiny).status.ok());
  CHECK_EQ(tiny.entries(), size_t(0));
  CHECK_EQ(tiny.bytes(), size_t(0));
  // Shared entries survive eviction.
  struct E final : HandQueryCache::Entry {
    size_t bytes() const override { return 600; }
  };
  auto e1 = small.insert("x1", std::make_shared<E>());
  for (int i = 0; i < 2000; ++i) small.insert("y" + std::to_string(i), std::make_shared<E>());
  CHECK(small.find("x1") == nullptr && e1 && e1->bytes() == 600);
  CHECK(small.bytes() <= small.max_bytes());
  // Hits return the same pointer; a second insert under a key keeps (and returns) the first entry.
  auto e2 = small.insert("x2", std::make_shared<E>());
  CHECK(small.find("x2") == e2 && small.find("x2") == e2);
  auto e3 = std::make_shared<E>();
  CHECK(small.insert("x2", e3) == e2 && small.find("x2") == e2);
  small.clear();
  CHECK(small.entries() == 0 && small.bytes() == 0);
}

// PLO5 and hold'em views.
TEST(plo_query_other_k) {
  HandQueryCache cache;
  const Synth s5 = make_synth(Variant::kPlo5, "Ts9s4c8d2h", 1500, 31);
  for (const char* key : {"made", "suits", "iso", "iso_board"}) {
    HandTableQuery q;
    q.group_by = {key};
    q.fields = kAllFields;
    CHECK(rows_match(all_rows(s5.view(), q, cache), brute(s5, key, [](size_t) { return true; }), 100));
  }
  HandTableQuery q;
  q.group_by = {"made"};
  q.filter = "AA***";
  q.fields = kAllFields;
  const PloRangeExpr aa = PloRangeExpr::parse("AA***", 5);
  CHECK(rows_match(all_rows(s5.view(), q, cache),
                   brute(s5, "made", [&](size_t i) { return aa.match(s5.hs.cards[i]) > 0; }), 100));
  // A K = 2 hold'em view (the PV1 engine): shape keys work, PLO categories are kUnsupported.
  const Synth s2 = make_synth(Variant::kNlhe, "Ts9s4c", 300, 32);
  q = HandTableQuery{};
  q.group_by = {"pair"};
  CHECK(query_hands(s2.view(), q, cache).status.ok());
  q.group_by = {"made"};
  CHECK(query_hands(s2.view(), q, cache).status.code == gs::api::Code::kUnsupported);
  q.group_by = {"pair"};
  q.filter = "top_pair";
  CHECK(query_hands(s2.view(), q, cache).status.code == gs::api::Code::kUnsupported);
}

// ---- OmahaSolver adapter (G2) ----

namespace {

TreeConfig pl_config(Street st, int pot, int stack, const char* bet, const char* raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s)
    c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

HandSet range_set(const char* expr, const std::vector<Card>& board) {
  const HandSpace space(4);
  std::vector<float> dense(space.size());
  PloRangeExpr::parse(expr, 4).evaluate(dense);
  return hand_set_from_dense(space, dense, mask_of_cards(board));
}

}  // namespace

// The plo.md §7 fixture "query_hands": a PLO4 river root; top-level `suits` rows sum to the range-level
// fields, root EVs to root_values().game_value, matchups and equity to a pairwise brute force; a drill-down
// page.
TEST(plo_query_omaha_river_invariant) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"));
  const auto board = board_of("Kh9h4c2d7h");
  std::array<HandSet, 2> hs = {range_set("AK**:$ds,KK**:$ss,99**,JT**:$ds@50", board),
                               range_set("AQ**:$ds,QQ**,87**:$ss", board)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  s.iterate(30);
  OmahaQueryData d = omaha_query_data(s, NodeRef{0, 0});
  CHECK_EQ(d.actor, 0);
  CHECK(d.actions.size() == size_t(tree.node(0).num_children));
  CHECK(d.board == board);
  CHECK(d.pot == 100);
  // Brute-force matchups and equity.
  for (int p = 0; p < 2; ++p) {
    const HandSet &me = *d.hands[p], &op = *d.hands[1 - p];
    bool ok = true;
    std::vector<HandRank> rank(size_t(op.size()));  // each opponent hand evaluated once
    for (int j = 0; j < op.size(); ++j) rank[size_t(j)] = evaluate_omaha(op.cards[size_t(j)].cards(), board);
    for (int i = 0; i < me.size(); i += 5) {
      double all = 0, score = 0;
      const HandRank ri = evaluate_omaha(me.cards[size_t(i)].cards(), board);
      for (int j = 0; j < op.size(); ++j) {
        if (me.masks[size_t(i)] & op.masks[size_t(j)]) continue;
        const double r = d.reach[1 - p][size_t(j)];
        all += r;
        const HandRank rj = rank[size_t(j)];
        score += r * (ri > rj ? 1.0 : ri == rj ? 0.5 : 0.0);
      }
      ok = ok && rel_close(d.matchups[p][size_t(i)], all, 1e-5);
      ok = ok && std::fabs(d.equity[p][size_t(i)] - (all > 0 ? score / all : 0)) < 1e-5;
    }
    CHECK(ok);
  }
  // Range-level fields from the solver directly.
  HandQueryCache cache;
  const std::vector<float> strat = s.average_strategy(NodeRef{0, 0});
  const OmahaRootValues rv = s.root_values();
  for (int p = 0; p < 2; ++p) {
    HandTableQuery q;
    q.group_by = {"suits"};
    q.fields = kAllFields;
    const HandTablePage pg = all_rows(d.view(p), q, cache);
    CHECK(pg.status.ok());
    double combos = 0, reach = 0;
    std::vector<double> rs(d.actions.size(), 0.0);
    const size_t n = size_t(d.hands[p]->size());
    for (size_t i = 0; i < n; ++i) {
      combos += d.hands[p]->weights[i];
      reach += d.reach[p][i];
      if (p == 0)
        for (size_t a = 0; a < rs.size(); ++a) rs[a] += d.reach[p][i] * strat[a * n + i];
    }
    double rc = 0, rr = 0;
    for (const auto& r : pg.rows) rc += r.combos, rr += r.reach;
    CHECK(rel_close(rc, combos, 1e-9) && rel_close(pg.totals.combos, combos, 1e-9));
    CHECK(rel_close(rr, reach, 1e-9) && rel_close(pg.totals.reach, reach, 1e-9));
    if (p == 0)
      for (size_t a = 0; a < rs.size(); ++a) CHECK(rel_close(pg.totals.freq[a], rs[a] / reach, 1e-9));
    CHECK(rel_close(pg.totals.ev, rv.game_value[size_t(p)], 1e-5));
    std::printf("  seat %d: %zu suit rows, %u hands, EV %.6f vs game value %.6f, equity %.4f\n", p,
                pg.rows.size(), pg.totals.hands, pg.totals.ev, rv.game_value[size_t(p)], pg.totals.equity);
    // A drill-down page: the first row's hands by made category, then by hand.
    HandTableQuery q2 = q;
    q2.group_by = {"made", "hand"};
    q2.within = pg.rows.front().key;
    const HandTablePage p2 = all_rows(d.view(p), q2, cache);
    CHECK(p2.status.ok() && p2.totals.hands == pg.rows.front().hands);
    HandTableQuery q3 = q2;
    q3.group_by = {"hand"};
    q3.within = p2.rows.front().key;
    q3.limit = 24;
    const HandTablePage p3 = query_hands(d.view(p), q3, cache);
    CHECK(p3.status.ok() && p3.rows.size() == std::min<size_t>(24, p2.rows.front().hands) &&
          p3.rows.front().leaf);
  }
  // A node below the root: reach is the product of the root strategy (the bet) for seat 0.
  const auto ch = tree.children(0);
  for (int a = 0; a < int(ch.size()); ++a) {
    if (tree.node(ch[size_t(a)]).kind != NodeKind::kDecision) continue;
    const OmahaQueryData c = omaha_query_data(s, NodeRef{ch[size_t(a)], 0});
    const size_t n = size_t(d.hands[0]->size());
    bool ok = true;
    for (size_t i = 0; i < n; ++i)
      ok = ok && rel_close(c.reach[0][i], d.reach[0][i] * strat[size_t(a) * n + i], 1e-6);
    for (size_t i = 0; i < size_t(d.hands[1]->size()); ++i) ok = ok && c.reach[1][i] == d.reach[1][i];
    CHECK(ok);
    CHECK(c.ev[0].empty() && c.actor == 1);
  }
}

// A turn root: river nodes below a chance card get their board, reach zero for hands holding the river card.
TEST(plo_query_omaha_turn_paths) {
  const ActionTree tree(pl_config(Street::kTurn, 60, 400, "pot", "pot"));
  const auto board = board_of("Qd8s5s2h");
  std::array<HandSet, 2> hs = {range_set("AA**,KQ**", board), range_set("JT**,88**", board)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  s.iterate(6);
  HandQueryCache cache;
  int checked = 0;
  for (const NodeRef r : s.decision_instances()) {
    if (tree.node(r.node).street != Street::kRiver || checked >= 5) continue;
    const OmahaQueryData d = omaha_query_data(s, r);
    CHECK(d.board.size() == 5);
    const CardMask bm = mask_of_cards(d.board);
    for (int p = 0; p < 2; ++p) {
      bool ok = true;
      for (int i = 0; i < d.hands[p]->size(); ++i)
        if (d.hands[p]->masks[size_t(i)] & bm) ok = ok && d.reach[p][size_t(i)] == 0;
      CHECK(ok);
      HandTableQuery q;
      q.group_by = {"made"};
      q.fields = kAllFields;
      const HandTablePage pg = query_hands(d.view(p), q, cache);
      CHECK(pg.status.ok());
      CHECK((pg.available & uint32_t(HandTableField::kEquity)) != 0);
      CHECK((pg.available & uint32_t(HandTableField::kEv)) == 0);
    }
    ++checked;
  }
  CHECK(checked == 5);
  // The turn root: no equity (not a river), EV from root_values.
  const OmahaQueryData d = omaha_query_data(s, NodeRef{0, 0});
  CHECK(d.equity[0].empty() && !d.ev[0].empty());
  bool threw = false;
  for (uint32_t i = 0; i < tree.size(); ++i)
    if (tree.node(i).kind == NodeKind::kChance) {
      try {
        omaha_query_data(s, NodeRef{i, 0});
      } catch (const std::invalid_argument&) {
        threw = true;
      }
      break;
    }
  CHECK(threw);
}

// PL6x fixes & spec coverage: stale custom within -> kNotFound, flatten >2048/overlapping/leaf/order2,
// eq:/ev: fractional/scientific/near-equal round-trip, pot_limit_max overflow, concurrent HandQueryCache,
// leaf fields (kFeatures, kNutRank, kStraightOuts, kBlocks), HandFilterSpec, iso_board xN, quoted custom
// refs, range_macros, preflop_class_of_hand, and hu_postflop_omaha_stub.
TEST(pl6x_api_edge_cases_and_spec_additions) {
  const auto board = board_of("AsKs7d");
  const HandSet hs = range_set("AA**,KK**,QQ**,JT98,AKQJ", board);
  const size_t n = size_t(hs.size());
  std::vector<float> reach(n, 1.0f), matchups(n, 50.0f), eq(n), ev(n), strat(2 * n), aev(2 * n);
  for (size_t i = 0; i < n; ++i) {
    eq[i] = float(i % 101) / 100.0f;
    ev[i] = float(int(i % 200) - 100) * 0.5f;
    strat[i] = 0.6f;
    strat[n + i] = 0.4f;
    aev[i] = ev[i] + 1.0f;
    aev[n + i] = ev[i] - 1.0f;
  }
  HandQueryView v;
  v.variant = Variant::kPlo4;
  v.hands = &hs;
  v.hands_key = 4242;
  v.board = board;
  v.actions = {"Check", "Bet 20"};
  v.reach = reach;
  v.matchups = matchups;
  v.strategy = strat;
  v.equity = eq;
  v.ev = ev;
  v.action_ev = aev;
  v.pot = 100.0;
  v.opp_total_reach = 100.0;
  v.values_key = 9999;

  HandQueryCache cache;

  // 1. Stale within = "custom:99" and "custom:Missing" -> Code::kNotFound (not kInvalidArgument).
  {
    HandTableQuery q;
    q.group_by = {"made"};
    q.custom_groups = {{"Aces", "AA**"}};
    q.within = "custom:99";
    CHECK(query_hands(v, q, cache).status.code == gs::api::Code::kNotFound);
    q.within = "custom:Missing";
    CHECK(query_hands(v, q, cache).status.code == gs::api::Code::kNotFound);
    q.within = "custom1:99";
    CHECK(query_hands(v, q, cache).status.code == gs::api::Code::kNotFound);
  }

  // 2. Quoted "custom group" reference in filter expression.
  {
    HandTableQuery q;
    q.group_by = {"made"};
    q.custom_groups = {{"Big Aces", "AA**"}};
    q.filter = "\"Big Aces\" && made:top_set";
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.ok() && p.totals.hands > 0);
  }

  // 3. HandFilterSpec structured filter.
  {
    HandTableQuery q;
    q.group_by = {"made"};
    gs::api::HandFilterSpec sp;
    sp.picks = {{"made:top_set", false}};
    q.filter_spec = sp;
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.ok());
    for (const auto& r : p.rows) CHECK(r.key == "made:top_set");
  }

  // 4. Leaf fields: kFeatures, kNutRank, kStraightOuts, kBlocks & iso_board "×N" multiplicity.
  {
    HandTableQuery q;
    q.group_by = {"hand"};
    q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kFeatures) |
               uint32_t(HandTableField::kNutRank) | uint32_t(HandTableField::kStraightOuts) |
               uint32_t(HandTableField::kBlocks);
    q.limit = 16;
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.ok() && !p.rows.empty());
    CHECK((p.available & uint32_t(HandTableField::kFeatures)) != 0);
    CHECK((p.available & uint32_t(HandTableField::kNutRank)) != 0);
    CHECK((p.available & uint32_t(HandTableField::kStraightOuts)) != 0);
    CHECK((p.available & uint32_t(HandTableField::kBlocks)) != 0);
    CHECK(p.rows.front().leaf);
    CHECK(p.rows.front().made_category != gs::api::kNoCategory);
    CHECK(p.rows.front().nut_rank >= 0);

    HandTableQuery qi;
    qi.group_by = {"iso_board"};
    qi.limit = 50;
    const HandTablePage pi = query_hands(v, qi, cache);
    CHECK(pi.status.ok() && !pi.rows.empty());
    bool saw_mult = false;
    for (const auto& r : pi.rows) {
      if (r.hands > 1 && r.label.find("×") != std::string::npos) saw_mult = true;
    }
    CHECK(saw_mult);
  }

  // 5. flatten = true: >2048 rows, overlapping keys, group_by = {"made", "hand"} (leaf == true), 64-bit order2.
  {
    HandTableQuery q;
    q.group_by = {"made", "hand"};
    q.flatten = true;
    q.limit = 32;
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.ok() && p.total_rows > 2048u && !p.rows.empty());
    CHECK(p.rows.front().leaf);

    HandTableQuery qo;
    qo.group_by = {"flag", "made"};
    qo.flatten = true;
    qo.limit = 32;
    const HandTablePage po = query_hands(v, qo, cache);
    CHECK(po.status.ok() && po.overlapping);

    HandTableQuery q64;
    q64.group_by = {"made", "iso_board"};
    q64.flatten = true;
    q64.limit = 16;
    const HandTablePage p64 = query_hands(v, q64, cache);
    CHECK(p64.status.ok() && !p64.rows.empty());
    CHECK(p64.rows.front().order2 != 0 || p64.rows.size() > 1);
  }

  // 6. eq:/ev: fractional, scientific (1e-5, 1e20), near-equal (25,25.0000000001) edges round-trip.
  {
    HandTableQuery q;
    q.group_by = {"eq:1e-5,25,25.0000000001,1e20"};
    const HandTablePage p = query_hands(v, q, cache);
    CHECK(p.status.ok() && !p.rows.empty());
    // Every emitted row key must round-trip cleanly as `within`!
    for (const auto& r : p.rows) {
      HandTableQuery qw;
      qw.group_by = {"made"};
      qw.within = r.key;
      const HandTablePage pw = query_hands(v, qw, cache);
      CHECK(pw.status.ok());
      CHECK_EQ(pw.totals.hands, r.hands);
    }

    HandTableQuery qev;
    qev.group_by = {"ev:-1e20,-1e-5,0,1e-5,1e20"};
    const HandTablePage pev = query_hands(v, qev, cache);
    CHECK(pev.status.ok() && !pev.rows.empty());
    for (const auto& r : pev.rows) {
      HandTableQuery qw;
      qw.group_by = {"made"};
      qw.within = r.key;
      CHECK(query_hands(v, qw, cache).status.ok());
    }
  }

  // 7. pot_limit_max near INT64_MAX (no signed overflow / UB).
  {
    const int64_t big = INT64_MAX - 10;
    CHECK_EQ(gs::api::pot_limit_max("pl", big, big, big), big);
    CHECK_EQ(gs::api::pot_limit_max("pl", 100, big, INT64_MAX / 2), big);
    CHECK_EQ(gs::api::pot_limit_max("nl", 100, big, 50), big);
  }

  // 8. range_macros & preflop_class_of_hand (Waugh RoundIndexer({4})).
  {
    CHECK(!gs::api::range_macros("plo4").empty());
    CHECK(!gs::api::range_macros("plo5").empty());
    CHECK(!gs::api::range_macros("plo6").empty());
    CHECK(gs::api::range_macros("nlhe").empty());

    const auto iso = gs::api::preflop_class_of_hand("plo4");
    CHECK_EQ(iso.size(), size_t(270725));
    uint16_t mx = 0;
    for (uint16_t c : iso) mx = std::max(mx, c);
    CHECK_EQ(mx, uint16_t(16431));
    // Verify matches gs::preflop_class directly on sample hands.
    const gs::HandSpace sp(4);
    for (uint32_t idx : {0u, 1000u, 50000u, 270724u}) {
      CHECK_EQ(iso[idx], uint16_t(gs::preflop_class(sp.hand(idx))));
    }
  }

  // 9. Concurrent query_hands on a shared HandQueryCache (4 threads).
  {
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, t]() {
        for (int iter = 0; iter < 15; ++iter) {
          HandTableQuery q;
          if ((t + iter) % 4 == 0)
            q.group_by = {"made"};
          else if ((t + iter) % 4 == 1)
            q.group_by = {"eqq:20"};
          else if ((t + iter) % 4 == 2)
            q.group_by = {"iso_board"};
          else {
            q.group_by = {"made", "draw"};
            q.flatten = true;
          }
          q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) |
                     uint32_t(HandTableField::kEquity);
          q.limit = 32;
          const HandTablePage p = query_hands(v, q, cache);
          if (!p.status.ok() || p.totals.hands != uint64_t(hs.size())) ++failures;
        }
      });
    }
    for (auto& th : workers) th.join();
    CHECK_EQ(failures.load(), 0);
  }

  // 10. hu_postflop_omaha_stub & hu_postflop_omaha_stub_blueprint + Solution::hand_space() / NodeView::hand_space.
  {
    const std::string spot = R"({
      "schema":"gs.spot/2",
      "game":{"variant":"plo4","limit":"pl","chip_unit":1,"bb":2},
      "start":{"street":"turn","board":"Kh7d2c9s","pot":20},
      "seats":[
        {"id":"BB","stack":90,"committed":10,"range":"AA**,KK**"},
        {"id":"BTN","stack":90,"committed":10,"range":"QQ**,JJ**"}
      ],
      "tree":{"kind":"sizes","sizes":{"turn":[{"seat":"BB","bet":"75%","raise":"pot"},{"seat":"BTN","bet":"75%","raise":"pot"}],
              "river":[{"seat":"BB","bet":"75%","raise":"pot"},{"seat":"BTN","bet":"75%","raise":"pot"}]}}
    })";
    auto wait_s = [](gs::api::Job& j, gs::api::JobState want) {
      const auto t0 = std::chrono::steady_clock::now();
      for (;;) {
        const auto p = j.progress(0);
        if (p.state == want || p.state == gs::api::JobState::kFailed) return p.state;
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > 15.0) return p.state;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    };
    for (const char* eng : {"hu_postflop_omaha_stub", "hu_postflop_omaha_stub_blueprint"}) {
      gs::api::Status st;
      gs::api::Job* j = gs::api::job_create(eng, st);
      CHECK(j != nullptr && st.ok());
      if (!j) continue;
      gs::api::EngineOptions eo{eng, 1, gs::api::Performance::kBalanced, "{}"};
      CHECK(j->build(spot, eo).ok());
      CHECK(wait_s(*j, gs::api::JobState::kReady) == gs::api::JobState::kReady);
      gs::api::Targets t;
      t.max_iterations = 2;
      CHECK(j->go(t).ok());
      CHECK(wait_s(*j, gs::api::JobState::kFinished) == gs::api::JobState::kFinished);
      gs::api::Solution* sol = j->solution();
      CHECK(sol != nullptr);
      if (sol) {
        CHECK(sol->hand_space().variant == "plo4" && sol->hand_space().cards == 4);
        CHECK(sol->capabilities().hand_tables);
        const gs::api::NodeView nv = sol->node({"-", gs::api::kStrategy});
        CHECK(nv.status.ok() && nv.hand_space.variant == "plo4" && nv.hand_space.cards == 4);
        HandTableQuery q;
        q.path = "-";
        q.group_by = {"made"};
        q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
        const HandTablePage p = sol->query_hands(q);
        CHECK(p.status.ok() && !p.rows.empty());
        gs_api_solution_release(sol);
      }
      gs_api_job_release(j);
    }
  }
}

// ---- PL7e (docs/design/pl7e.md §2): the "holds" group key ----

namespace {

// Brute-force "holds" rows: every present hand adds its aggregates to the row of each card it holds.
std::map<uint64_t, BruteRow> brute_holds(const Synth& s) {
  const CardMask bm = mask_of_cards(s.board);
  const size_t m = size_t(s.hs.size()), na = s.actions.size();
  std::map<uint64_t, BruteRow> out;
  for (size_t i = 0; i < m; ++i) {
    if ((s.hs.masks[i] & bm) || s.reach[i] <= 0) continue;
    const HoleCards& h = s.hs.cards[i];
    for (int c = 0; c < h.k; ++c) {
      BruteRow& r = out[uint64_t(h.c[size_t(c)])];
      if (r.rs.empty()) r.rs.assign(na, 0), r.ws.assign(na, 0), r.wsa.assign(na, 0);
      const double re = s.reach[i], w = re * s.matchups[i];
      ++r.hands;
      r.combos += s.hs.weights[i];
      r.reach += re;
      r.w += w;
      r.wev += w * s.ev[i];
      r.weq += w * s.equity[i];
      for (size_t a = 0; a < na; ++a) {
        r.rs[a] += re * s.strategy[a * m + i];
        r.ws[a] += w * s.strategy[a * m + i];
        r.wsa[a] += w * s.strategy[a * m + i] * s.action_ev[a * m + i];
      }
    }
  }
  return out;
}

}  // namespace

// holds: one overlapping row per held card (brute force), board cards give no row, keys / labels / order,
// `within` = holds:<card>, single-level only, hold'em and PLO5 hand spaces, preflop.
TEST(pl7e_holds_group_key) {
  HandQueryCache cache;
  for (const char* board : {"Kh9h4c", "Kh9h4c2d", "Kh9h4c2d7h"}) {
    const Synth s = make_synth(Variant::kPlo4, board, 3000, 71);
    const HandQueryView v = s.view();
    HandTableQuery q;
    q.group_by = {"holds"};
    q.fields = kAllFields;
    const HandTablePage p = all_rows(v, q, cache);
    CHECK(p.status.ok());
    CHECK(p.overlapping);
    CHECK(rows_match(p, brute_holds(s), 100));
    const CardMask bm = mask_of_cards(s.board);
    uint32_t held = 0;
    for (const auto& r : p.rows) {
      CHECK(r.order < 52 && !(bm & card_bit(Card(r.order))));  // board cards give no row
      CHECK(r.key == "holds:" + card_string(Card(r.order)));
      CHECK(!r.leaf);
      held += r.hands;
    }
    CHECK_EQ(held, 4 * p.totals.hands);  // each hand sits in its 4 card rows
    CHECK(p.total_rows <= uint64_t(52 - s.board.size()));
  }

  // Labels, label order, `within`.
  const Synth s = make_synth(Variant::kPlo4, "Kh9h4c", 3000, 72);
  const HandQueryView v = s.view();
  HandTableQuery q;
  q.group_by = {"holds"};
  q.sort_key = "label";
  q.descending = false;
  q.fields = kAllFields;
  const HandTablePage p = all_rows(v, q, cache);
  CHECK(p.status.ok() && !p.rows.empty());
  for (size_t i = 1; i < p.rows.size(); ++i) CHECK(p.rows[i - 1].order < p.rows[i].order);
  const gs::api::HandTableRow* ah = nullptr;
  for (const auto& r : p.rows)
    if (r.key == "holds:Ah") ah = &r;
  CHECK(ah != nullptr);
  if (ah) {
    CHECK(ah->label == "A\xE2\x99\xA5");  // A♥
    CHECK_EQ(ah->order, uint64_t(*parse_card("Ah")));
    // within = holds:Ah lists exactly the row's hands; a grouped level below it sums to the row.
    HandTableQuery w;
    w.within = "holds:Ah";
    w.fields = kAllFields;
    const HandTablePage hp = all_rows(v, w, cache);
    CHECK(hp.status.ok());
    CHECK_EQ(hp.total_rows, uint64_t(ah->hands));
    CHECK(rel_close(hp.totals.reach, ah->reach, 1e-9));
    CHECK(rel_close(hp.totals.ev, ah->ev, 1e-9));
    for (const auto& r : hp.rows) {
      CHECK(r.key.rfind("holds:Ah/hand:", 0) == 0);
      CHECK(r.label.find("Ah") != std::string::npos);
    }
    w.group_by = {"made"};
    const HandTablePage mp = all_rows(v, w, cache);
    CHECK(mp.status.ok());
    uint32_t sum = 0;
    for (const auto& r : mp.rows) {
      sum += r.hands;
      CHECK(r.key.rfind("holds:Ah/made:", 0) == 0);
    }
    CHECK_EQ(sum, ah->hands);
  }
  // A board card's row does not exist: a stale `within` (kNotFound); malformed card keys: kInvalidArgument.
  {
    HandTableQuery w;
    w.within = "holds:Kh";
    CHECK(query_hands(v, w, cache).status.code == gs::api::Code::kNotFound);
    for (const char* bad : {"holds:ah", "holds:AH", "holds:A", "holds:Ahh", "holds:1h", "holds:"}) {
      w.within = bad;
      const auto st = query_hands(v, w, cache).status;
      CHECK(st.code == gs::api::Code::kInvalidArgument && st.location == "within");
    }
  }
  // Single level only (also flattened).
  for (const auto& chain : {std::vector<std::string>{"holds", "made"}, std::vector<std::string>{"made", "holds"}}) {
    HandTableQuery c;
    c.group_by = chain;
    auto st = query_hands(v, c, cache).status;
    CHECK(st.code == gs::api::Code::kInvalidArgument);
    CHECK(st.location == (chain[0] == "holds" ? "group_by/0" : "group_by/1"));
    c.flatten = true;
    st = query_hands(v, c, cache).status;
    CHECK(st.code == gs::api::Code::kInvalidArgument);
  }
  // Under a filter: only the filtered hands count; a card no filtered hand holds has no row.
  {
    HandTableQuery f;
    f.group_by = {"holds"};
    f.filter = "AA**";
    const HandTablePage fp = all_rows(v, f, cache);
    CHECK(fp.status.ok());
    const PloRangeExpr aa = PloRangeExpr::parse("AA**", 4);
    uint32_t n = 0;
    for (size_t i = 0; i < size_t(s.hs.size()); ++i)
      if (!(s.hs.masks[i] & mask_of_cards(s.board)) && s.reach[i] > 0 && aa.match(s.hs.cards[i]) > 0) ++n;
    CHECK_EQ(fp.totals.hands, n);
    uint32_t aces = 0;
    for (const auto& r : fp.rows)
      if (rank_of(Card(r.order)) == 12) aces += r.hands;
    CHECK(aces >= 2 * n);  // every hand holds at least two aces
  }

  // PLO5 and hold'em hand spaces; preflop (no board).
  const Synth s5 = make_synth(Variant::kPlo5, "Ts9s4c8d2h", 1500, 73);
  q = HandTableQuery{};
  q.group_by = {"holds"};
  q.fields = kAllFields;
  const HandTablePage p5 = all_rows(s5.view(), q, cache);
  CHECK(rows_match(p5, brute_holds(s5), 100));
  uint32_t held5 = 0;
  for (const auto& r : p5.rows) held5 += r.hands;
  CHECK_EQ(held5, 5 * p5.totals.hands);
  const Synth s2 = make_synth(Variant::kNlhe, "Ts9s4c", 300, 74);
  const HandTablePage p2 = all_rows(s2.view(), q, cache);
  CHECK(p2.status.ok());
  CHECK(rows_match(p2, brute_holds(s2), 100));
  uint32_t held2 = 0;
  for (const auto& r : p2.rows) held2 += r.hands;
  CHECK_EQ(held2, 2 * p2.totals.hands);
  q.within = "holds:As";
  q.group_by = {};
  CHECK(query_hands(s2.view(), q, cache).status.ok());
  const Synth sp = make_synth(Variant::kPlo4, "", 2000, 75);
  q = HandTableQuery{};
  q.group_by = {"holds"};
  q.fields = kAllFields;
  CHECK(rows_match(all_rows(sp.view(), q, cache), brute_holds(sp), 100));

  // The key is listed (additive: last).
  const gs::api::StringVec keys = gs::api::hand_group_keys();
  CHECK(!keys.empty() && keys.back() == "holds");
}

// The cost of "holds" on a PLO4 flop-sized hand set (every hand off the board: 211,876), measured once and
// reported, not gated (pl7e.md §2: target <= 16 ms per query on the real engine).
TEST(pl7e_holds_cost) {
  const std::vector<Card> board = board_of("Kh9h4c");
  const HandSpace space(4);
  std::vector<float> dense(space.size(), 1.0f);
  const HandSet hs = hand_set_from_dense(space, dense, mask_of_cards(board));
  CHECK_EQ(hs.size(), 211876);
  const size_t n = size_t(hs.size()), na = 3;
  std::mt19937_64 rng(76);
  std::uniform_real_distribution<float> u01(0.f, 1.f);
  std::vector<float> reach(n), matchups(n), ev(n), eq(n), strat(na * n), aev(na * n);
  for (size_t i = 0; i < n; ++i) {
    reach[i] = u01(rng);
    matchups[i] = 1 + 100 * u01(rng);
    ev[i] = 100 * u01(rng) - 20;
    eq[i] = u01(rng);
    float sum = 0;
    for (size_t a = 0; a < na; ++a) sum += strat[a * n + i] = u01(rng) + 0.01f;
    for (size_t a = 0; a < na; ++a) strat[a * n + i] /= sum, aev[a * n + i] = 80 * u01(rng) - 10;
  }
  HandQueryView v;
  v.variant = Variant::kPlo4;
  v.board = board;
  v.hands = &hs;
  v.reach = reach;
  v.matchups = matchups;
  v.actions = {"X", "B50", "B100"};
  v.strategy = strat;
  v.ev = ev;
  v.equity = eq;
  v.action_ev = aev;
  v.pot = 100;
  HandQueryCache cache;
  HandTableQuery q;
  q.group_by = {"holds"};
  q.sort_key = "label";
  q.descending = false;
  q.limit = 52;
  q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);  // the Key cards tab's Strategy view
  const auto t0 = std::chrono::steady_clock::now();
  const HandTablePage p = query_hands(v, q, cache);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(p.status.ok());
  CHECK_EQ(p.total_rows, uint64_t(49));
  CHECK_EQ(p.totals.hands, uint32_t(n));
  uint32_t held = 0;
  for (const auto& r : p.rows) held += r.hands;
  CHECK_EQ(held, uint32_t(4 * n));
  q.fields = kAllFields;
  const auto t1 = std::chrono::steady_clock::now();
  CHECK(query_hands(v, q, cache).status.ok());
  const double ms_all = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
  std::printf("  holds on a PLO4 flop (%zu hands): %.1f ms (freq + EV), %.1f ms (all fields); target <= 16 ms\n", n,
              ms, ms_all);
}
