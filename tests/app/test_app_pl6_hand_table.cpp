// PL6 (docs/design/pl6.md §3.6; plo_ui.md §7.4): HandTableModel against the real query_hands over a synthetic
// PLO4 node (no engine): pages and placeholders, prefetch, expand / collapse, expand-all cap, stale `within`,
// refreshes with frozen order, the page cache, stale deliveries.
#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "app/hand_table_model.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
using Kind = HandTableChange::Kind;

namespace {

// A PLO4 turn node with n random hands, deterministic values; `scale` changes the values (a later iteration).
struct Server {
  std::vector<gs::Card> board;
  gs::HandSet hs;
  std::vector<float> reach, ev, equity, strategy;
  gs::HandQueryCache cache;
  int queries = 0;

  Server(int n, uint64_t seed) {
    board = {gs::Card(4 * 11 + 3), gs::Card(4 * 7 + 1), gs::Card(4 * 2 + 0),
             gs::Card(4 * 9 + 2)};  // Ks9d4c Jh
    gs::CardMask bm = 0;
    for (auto c : board) bm |= gs::card_bit(c);
    const gs::HandSpace space(4);
    std::vector<float> dense(space.size(), 0.f);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<uint32_t> pick(0, space.size() - 1);
    for (int i = 0; i < n; ++i) dense[pick(rng)] = 1.f;
    hs = gs::hand_set_from_dense(space, dense, bm);
    set_values(1.0);
  }
  // `mult` reorders the EVs (another multiplier: another order), `scale` scales them.
  void set_values(double scale, uint32_t mult = 104729u) {
    const size_t m = size_t(hs.size());
    reach.assign(m, 0), ev.assign(m, 0), equity.assign(m, 0), strategy.assign(2 * m, 0);
    for (size_t i = 0; i < m; ++i) {
      reach[i] = 0.25f + float((hs.ids[i] * 7919u) % 1000) / 1000.f;
      ev[i] = float(scale * double((hs.ids[i] * mult) % 1000));
      equity[i] = float((hs.ids[i] % 997) / 997.0);
      strategy[i] = float(((hs.ids[i] / 3) % 100) / 100.0);
      strategy[m + i] = 1 - strategy[i];
    }
  }
  api::HandTablePage serve(const api::HandTableQuery& q) {
    ++queries;
    gs::HandQueryView v;
    v.variant = gs::Variant::kPlo4;
    v.board = board;
    v.hands = &hs;
    v.reach = reach;
    v.actions = {"X", "B30"};
    v.strategy = strategy;
    v.ev = ev;
    v.equity = equity;
    v.pot = 60;
    return gs::query_hands(v, q, cache);
  }
};

// Runs every request until none is left.
int drain(HandTableModel& m, Server& s) {
  int n = 0;
  for (int round = 0; round < 1000; ++round) {
    const auto rq = m.requests();
    if (rq.empty()) break;
    for (const auto& r : rq) m.deliver(r.id, s.serve(r.query)), ++n;
  }
  return n;
}

HandTableSettings settings(std::vector<std::string> chain) {
  HandTableSettings st;
  st.chain = std::move(chain);
  st.fields = 31;
  return st;
}

// The flat model as row keys (placeholders "?").
std::vector<std::string> keys(const HandTableModel& m) {
  std::vector<std::string> out;
  for (int i = 0; i < m.row_count(); ++i) {
    const auto r = m.row(i);
    out.push_back(r.loaded ? r.row->key : "?");
  }
  return out;
}

// Every loaded row's key appears once in the flat model.
bool unique_keys(const HandTableModel& m) {
  std::vector<std::string> k;
  for (const auto& x : keys(m))
    if (x != "?") k.push_back(x);
  std::sort(k.begin(), k.end());
  return std::adjacent_find(k.begin(), k.end()) == k.end();
}

// The top level's rows [first, first + n) (depth 0, in flat order) equal a fresh query's: loaded, same keys
// and EVs.
int top_mismatches(const HandTableModel& m, Server& s, int first, int n) {
  api::HandTableQuery q = m.query_for("", 0, 0);
  q.offset = uint32_t(first), q.limit = uint32_t(n);
  const api::HandTablePage fresh = s.serve(q);
  std::vector<HandTableVisibleRow> top;
  for (int i = 0; i < m.row_count(); ++i)
    if (m.row(i).depth == 0) top.push_back(m.row(i));
  int bad = 0;
  for (int i = 0; i < n; ++i) {
    if (size_t(first + i) >= top.size() || size_t(i) >= fresh.rows.size()) {
      ++bad;
      continue;
    }
    const auto& r = top[size_t(first + i)];
    if (!r.loaded || r.row->key != fresh.rows[size_t(i)].key || r.row->ev != fresh.rows[size_t(i)].ev) ++bad;
  }
  return bad;
}

}  // namespace

TEST(app_pl6_hand_table_pages_and_placeholders) {
  Server s(3000, 1);
  HandTableModel m;
  m.set_context({"sol", "r:0", 0});
  m.set_settings(settings({"hand"}));
  auto ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0].kind == Kind::kReset);
  CHECK_EQ(m.row_count(), 0);
  // First round: the top level's first page only (nothing is known yet).
  auto rq = m.requests();
  CHECK_EQ(rq.size(), size_t(1));
  CHECK(rq[0].query.offset == 0 && rq[0].query.limit == 200 &&
        rq[0].query.group_by == std::vector<std::string>{"hand"});
  CHECK(rq[0].query.path == "r:0" && rq[0].query.seat == 0);
  m.deliver(rq[0].id, s.serve(rq[0].query));
  const int total = m.row_count();
  CHECK(total > 2000);
  ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0] == (HandTableChange{Kind::kInserted, 0, total}));
  CHECK(m.row(0).loaded && m.row(199).loaded && !m.row(200).loaded && m.row(200).row == nullptr);
  CHECK(m.row(0).row->leaf && !m.row(0).expandable);
  CHECK(m.totals().has_value() && int(m.totals()->hands) == total);
  // The viewport (rows 0-49) plus one page ahead: page 1 is prefetched.
  rq = m.requests();
  CHECK(rq.size() == 1 && rq[0].query.offset == 200);
  CHECK(m.requests().empty());  // in flight: not asked twice
  CHECK_EQ(m.in_flight(), size_t(1));
  m.deliver(rq[0].id, s.serve(rq[0].query));
  ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0] == (HandTableChange{Kind::kChanged, 200, 200}));
  // Scrolling far loads that page and the next.
  m.set_viewport(1000, 40);
  rq = m.requests();
  CHECK(rq.size() == 2 && rq[0].query.offset == 1000 && rq[1].query.offset == 1200);
  for (const auto& r : rq) m.deliver(r.id, s.serve(r.query));
  CHECK(m.row(1000).loaded && m.row(1399).loaded && !m.row(1400).loaded);
  // Rows equal one big query's.
  api::HandTableQuery all = m.query_for("", 0, 0);
  all.limit = 5000;
  const api::HandTablePage big = s.serve(all);
  for (int i : {0, 199, 200, 1000, 1399}) CHECK(m.row(i).row->key == big.rows[size_t(i)].key);
}

TEST(app_pl6_hand_table_expand_collapse) {
  Server s(4000, 2);
  HandTableModel m;
  m.set_context({"sol", "p", 0});
  m.set_settings(settings({"made", "draw", "iso"}));
  drain(m, s);
  m.take_changes();
  const int top = m.row_count();
  CHECK(top > 3 && top <= 22);
  CHECK(m.row(0).expandable && !m.row(0).expanded && m.row(0).depth == 0);
  const std::string k0 = m.row(0).row->key;
  // Expand: no rows until the child's first page arrives, then one insertion below the row.
  CHECK(m.expand(0));
  CHECK(!m.expand(0));
  CHECK(m.take_changes().empty());
  auto rq = m.requests();
  CHECK(rq.size() == 1 && rq[0].query.within == k0 &&
        rq[0].query.group_by == (std::vector<std::string>{"draw", "iso"}));
  m.deliver(rq[0].id, s.serve(rq[0].query));
  const int kids = m.row_count() - top;
  CHECK(kids > 0);
  auto ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0] == (HandTableChange{Kind::kInserted, 1, kids}));
  CHECK(m.row(1).depth == 1 && m.row(1).row->key.rfind(k0 + "/draw:", 0) == 0 && m.row(0).expanded);
  // The children of the expanded row sum to it.
  uint32_t hands = 0;
  for (int i = 1; i <= kids; ++i) hands += m.row(i).row->hands;
  CHECK_EQ(hands, m.row(0).row->hands);
  // Second level, then the last level (iso) is not expandable.
  CHECK(m.expand(1));
  drain(m, s);
  CHECK(m.row(2).depth == 2 && !m.row(2).expandable);
  CHECK(!m.expand(2));
  m.take_changes();
  // Collapse the top row: one removal of everything below it; re-expanding needs no query (levels are kept).
  const int before = m.row_count();
  CHECK(m.collapse(0));
  ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0].kind == Kind::kRemoved && ch[0].index == 1 && ch[0].count == before - top);
  CHECK_EQ(m.row_count(), top);
  CHECK(!m.collapse(0));
  CHECK(m.expand(0));
  CHECK(m.requests().empty());
  CHECK_EQ(m.row_count(), before);  // the inner expansion is remembered
  ch = m.take_changes();
  CHECK(ch.size() == 1 && ch[0] == (HandTableChange{Kind::kInserted, 1, before - top}));
  CHECK(m.find(k0) == 0 && m.find("nope") == -1);
}

TEST(app_pl6_hand_table_expand_all_cap) {
  Server s(30000, 3);
  HandTableModel m;
  m.set_context({"sol", "p", 1});
  m.set_settings(settings({"pair", "hand"}));
  drain(m, s);
  const int top = m.row_count();
  m.take_changes();
  m.expand_all();
  drain(m, s);
  CHECK(m.row_count() <= HandTableModel::kMaxVisible);
  CHECK(m.row_count() > top);
  CHECK(!m.status().empty());  // stopped short: about 26,000 hands do not fit
  int expanded = 0;
  for (int i = 0; i < m.row_count(); ++i) expanded += m.row(i).expanded;
  CHECK(expanded >= 1 && expanded < top);
  // A chain that fits expands fully.
  HandTableModel m2;
  m2.set_context({"sol", "p", 1});
  m2.set_settings(settings({"pair", "suits", "top2"}));
  drain(m2, s);
  m2.expand_all();
  drain(m2, s);
  CHECK(m2.status().empty());
  for (int i = 0; i < m2.row_count(); ++i) CHECK(!m2.row(i).expandable || m2.row(i).expanded);
  m2.collapse_all();
  int depth0 = 0;
  for (int i = 0; i < m2.row_count(); ++i) depth0 += m2.row(i).depth == 0;
  CHECK_EQ(depth0, m2.row_count());
}

TEST(app_pl6_hand_table_stale_within) {
  Server s(3000, 4);
  HandTableModel m;
  m.set_settings(settings({"made", "iso"}));
  drain(m, s);
  const int top = m.row_count();
  CHECK(m.expand(0));
  auto rq = m.requests();
  CHECK(rq.size() == 1);
  m.take_changes();
  // The group vanished (another iteration): kNotFound on its level collapses it into its parent.
  api::HandTablePage gone;
  gone.status = {api::Code::kNotFound, "group no longer present", "within"};
  m.deliver(rq[0].id, gone);
  CHECK(m.status() == "Group no longer present");
  CHECK_EQ(m.row_count(), top);
  CHECK(!m.row(0).expanded);
  CHECK(m.requests().empty());
  // The same after rows were shown.
  CHECK(m.expand(0));
  drain(m, s);
  CHECK(m.row_count() > top);
  m.take_changes();
  m.set_values_stamp(5, false);
  rq = m.requests();
  CHECK(rq.size() >= 2);  // the top page and the child's pages reload
  for (const auto& r : rq) {
    if (!r.query.within.empty()) {
      m.deliver(r.id, gone);
    } else {
      m.deliver(r.id, s.serve(r.query));
    }
  }
  CHECK_EQ(m.row_count(), top);
  const auto ch = m.take_changes();
  CHECK(std::any_of(ch.begin(), ch.end(),
                    [](const HandTableChange& c) { return c.kind == Kind::kRemoved && c.index == 1; }));
}

TEST(app_pl6_hand_table_refresh_frozen) {
  Server s(4000, 5);
  HandTableModel m;
  m.set_settings(settings({"top2", "iso"}));
  drain(m, s);
  CHECK(m.expand(0));
  drain(m, s);
  const std::vector<std::string> before = keys(m);
  m.take_changes();
  // While solving: values change, order stays; only `changed` notifications.
  s.set_values(-3.0);  // EVs flip sign: a re-sort by reach would not change, but values do
  m.set_values_stamp(2, true);
  const auto rq = m.requests();
  CHECK_EQ(rq.size(), size_t(2));  // one refresh per loaded level
  for (const auto& r : rq) CHECK(r.query.offset == 0 && r.query.limit >= 200);
  for (const auto& r : rq) m.deliver(r.id, s.serve(r.query));
  CHECK(keys(m) == before);
  const auto ch = m.take_changes();
  CHECK(!ch.empty());
  for (const auto& c : ch) CHECK(c.kind == Kind::kChanged);
  CHECK(m.row(0).row->ev < 0);
  // A sort by EV while solving: the frozen refresh keeps the old order although EVs reversed.
  HandTableSettings st = settings({"iso"});
  st.sort_key = "ev";
  m.set_settings(st);
  s.set_values(1.0);
  drain(m, s);
  const std::vector<std::string> by_ev = keys(m);
  s.set_values(-1.0);
  m.set_values_stamp(3, true);
  drain(m, s);
  CHECK(keys(m) == by_ev);
  // Not solving: pages reload in the server's order.
  m.set_values_stamp(4, false);
  drain(m, s);
  std::vector<std::string> now = keys(m);
  CHECK(now != by_ev);
}

TEST(app_pl6_hand_table_cache_and_generations) {
  Server s(3000, 6);
  HandTableModel m;
  m.set_settings(settings({"suits", "iso"}));
  drain(m, s);
  const int q1 = s.queries;
  const std::vector<std::string> a = keys(m);
  // Another sort, then back: the first settings' pages come from the page cache.
  HandTableSettings st = settings({"suits", "iso"});
  st.sort_key = "label";
  m.set_settings(st);
  drain(m, s);
  const int q2 = s.queries;
  CHECK(q2 > q1);
  m.set_settings(settings({"suits", "iso"}));
  CHECK(m.requests().empty());
  CHECK(keys(m) == a);
  CHECK_EQ(s.queries, q2);
  // A delivery from before a reset is ignored.
  m.set_settings(st);
  m.set_values_stamp(77, false);  // not in the page cache
  const auto rq = m.requests();
  CHECK_EQ(rq.size(), size_t(1));
  m.set_context({"other", "p", 0});
  for (const auto& r : rq) m.deliver(r.id, s.serve(r.query));
  CHECK_EQ(m.row_count(), 0);
  CHECK_EQ(m.in_flight(), size_t(0));
  // A query error shows in the status line.
  HandTableSettings bad = settings({"made", "bogus"});
  m.set_settings(bad);
  CHECK_EQ(drain(m, s), 1);  // a failed page is not asked again
  CHECK(m.status().find("bogus") != std::string::npos);
  // query_for slices the chain by depth; cache keys separate stamps.
  m.set_settings(settings({"made", "draw", "iso"}));
  const api::HandTableQuery q = m.query_for("made:set", 1, 2);
  CHECK(q.group_by == (std::vector<std::string>{"draw", "iso"}) && q.within == "made:set" && q.offset == 400);
  const std::string k1 = m.cache_key(q);
  m.set_values_stamp(9, false);
  CHECK(m.cache_key(q) != k1);
}

// Pages in flight when the values stamp changes (review finding): not kept with the old values.
TEST(app_pl6_hand_table_stamp_in_flight) {
  for (const bool solving : {false, true}) {
    Server s(30000, 7);
    HandTableModel m;
    m.set_context({"sol", "p", 0});
    m.set_settings(settings({"hand"}));
    drain(m, s);
    m.set_viewport(2000, 40);
    const auto rq = m.requests();
    CHECK_EQ(rq.size(), size_t(2));  // pages 10 and 11
    std::vector<api::HandTablePage> old;
    for (const auto& r : rq) old.push_back(s.serve(r.query));  // answered with the old values
    s.set_values(2.0);                                         // same order (by reach), new EVs
    m.set_values_stamp(2, solving);
    if (solving) {
      // The refresh goes out first and answers before the old pages.
      const auto rf = m.requests();
      CHECK(rf.size() == 1 && rf[0].query.limit == 400);
      for (const auto& r : rf) m.deliver(r.id, s.serve(r.query));
    }
    for (size_t i = 0; i < rq.size(); ++i) m.deliver(rq[i].id, old[i]);
    drain(m, s);
    CHECK_EQ(top_mismatches(m, s, 2000, 400), 0);
    CHECK_EQ(m.in_flight(), size_t(0));
    m.set_viewport(0, 50);  // not solving: the first pages reload when back in view
    drain(m, s);
    CHECK_EQ(top_mismatches(m, s, 0, 400), 0);
  }
  // A refresh answered after a newer stamp is ignored (the newer refresh carries the values).
  Server s(3000, 8);
  HandTableModel m;
  m.set_settings(settings({"hand"}));
  drain(m, s);
  m.set_values_stamp(2, true);
  const auto r2 = m.requests();
  const api::HandTablePage p2 = s.serve(r2.at(0).query);
  s.set_values(3.0);
  m.set_values_stamp(3, true);
  const auto r3 = m.requests();
  m.deliver(r3.at(0).id, s.serve(r3.at(0).query));
  m.deliver(r2.at(0).id, p2);
  CHECK_EQ(top_mismatches(m, s, 0, 400), 0);
}

// A reload in another order: rows of pages out of view keep the old order until they reload, but a key never
// shows twice (review finding: expanded keys were walked twice).
TEST(app_pl6_hand_table_reload_no_duplicates) {
  Server s(30000, 9);
  HandTableModel m;
  m.set_context({"sol", "p", 0});
  HandTableSettings st = settings({"iso", "hand"});
  st.sort_key = "ev";
  m.set_settings(st);
  drain(m, s);
  m.set_viewport(3000, 40);  // pages 15 and 16
  drain(m, s);
  m.set_viewport(0, 50);
  for (int i = 0; i < 3; ++i) CHECK(m.expand(i * 7));  // expanded keys that will move
  drain(m, s);
  CHECK(unique_keys(m));
  const int before = m.row_count();
  s.set_values(1.0, 7907u);  // another EV order
  m.set_values_stamp(2, false);
  drain(m, s);
  CHECK(unique_keys(m));
  CHECK_EQ(top_mismatches(m, s, 0, 50), 0);  // the viewport is in the new order
  // The row count is the top level plus the expanded groups' hands, each once.
  api::HandTableQuery tq = m.query_for("", 0, 0);
  tq.limit = 1;
  const int expect = int(s.serve(tq).total_rows);
  int hands = 0;
  for (int i = 0; i < m.row_count(); ++i) {
    const auto r = m.row(i);
    if (r.expanded) hands += int(r.row->hands);
  }
  CHECK_EQ(m.row_count(), expect + hands);
  CHECK(before > 0);
  // Scrolling back to the stale pages reloads them in the new order.
  m.set_viewport(3000, 40);
  drain(m, s);
  CHECK(unique_keys(m));
}

// Expand-all over a large level (review finding): every top row is considered, counts come before the
// expansion, and it stops exactly at the first row that does not fit.
TEST(app_pl6_hand_table_expand_all_large) {
  Server s(30000, 3);
  for (const auto& chain :
       {std::vector<std::string>{"iso", "hand"}, std::vector<std::string>{"suits", "iso", "hand"}}) {
    HandTableModel m;
    m.set_context({"sol", "p", 1});
    m.set_settings(settings(chain));
    drain(m, s);
    m.expand_all();
    const int q0 = s.queries;
    drain(m, s);
    std::printf("  expand-all %s...: %d queries, %d rows, status \"%s\"\n", chain[0].c_str(), s.queries - q0,
                m.row_count(), m.status().c_str());
    CHECK(m.row_count() <= HandTableModel::kMaxVisible);
    CHECK(!m.status().empty());
    CHECK(unique_keys(m));
    // Breadth first, in row order: the first expandable row left collapsed (at the shallowest depth) does not
    // fit, and no row after it at that depth is expanded.
    int stop_depth = -1, stop_row = -1;
    for (int d = 0; d + 1 < int(chain.size()) && stop_row < 0; ++d)
      for (int i = 0; i < m.row_count(); ++i) {
        const auto r = m.row(i);
        if (r.depth != d) continue;
        CHECK(r.loaded);
        if (r.loaded && r.expandable && !r.expanded) {
          stop_depth = d, stop_row = i;
          break;
        }
      }
    CHECK(stop_row >= 0);
    if (stop_row < 0) continue;
    api::HandTableQuery q = m.query_for(m.row(stop_row).row->key, stop_depth + 1, 0);
    q.limit = 1;
    const uint64_t kids = s.serve(q).total_rows;
    CHECK(uint64_t(m.row_count()) + kids > uint64_t(HandTableModel::kMaxVisible));
    for (int i = stop_row + 1; i < m.row_count(); ++i)
      if (m.row(i).depth == stop_depth) CHECK(!m.row(i).expanded);
    // Expanded `hand` groups show one row per hand once their pages load (placeholders until then).
    int leaf_rows = 0, leaf_expect = 0;
    for (int i = 0; i < m.row_count(); ++i) {
      const auto r = m.row(i);
      if (r.depth + 2 == int(chain.size()) && r.expanded) leaf_expect += int(r.row->hands);
      leaf_rows += r.depth + 1 == int(chain.size());
    }
    CHECK_EQ(leaf_rows, leaf_expect);
  }
}
