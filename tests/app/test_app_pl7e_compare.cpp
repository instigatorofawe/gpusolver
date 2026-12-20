// PL7e-3 (docs/design/pl7e.md §4): Compare with Blueprint for PLO.
//  * PloCompareModel on hand-made pages: the join by group key (leaf rows through the link's suit map), the
//    before -> after cells with the change in points, EV change, the kEvDiff diverging heat, the default
//    largest-shift-first order and the other sort keys, the blueprint caption, TSV.
//  * fetch_plo_compare / plo_range_node on the stub engines (hu_postflop_omaha_stub as the exact solve,
//    hu_postflop_omaha_stub_blueprint as the blueprint) at a small 3-bet-pot PLO4 flop.
//  * AppModel::compare_with_blueprint for a PLO exact window linked to a blueprint window: path translation (a
//    postflop-rooted blueprint), the hand view's chain and filter on both sides, the default chain, the errors.
//  * The gating helpers and Compare Nodes' reason for PLO.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "app/app_model.hpp"
#include "app/browser_model.hpp"
#include "app/compare_nodes.hpp"
#include "app/live_seats.hpp"
#include "app/plo_browser.hpp"
#include "app/plo_compare.hpp"
#include "app/spot_document.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
using nlohmann::json;

namespace {

constexpr uint32_t kFreqEv = uint32_t(api::HandTableField::kFreq) | uint32_t(api::HandTableField::kEv);

api::Action act(const char* token, const char* label, api::ActionKind kind) {
  api::Action a;
  a.token = token;
  a.label = label;
  a.kind = kind;
  a.seat = 0;
  return a;
}

api::NodeView node(bool abstracted) {
  api::NodeView n;
  n.header.path = "-";
  n.header.kind = api::NodeKind::kDecision;
  n.header.street = api::Street::kFlop;
  n.header.actor = 0;
  n.header.pot = 100;
  n.header.actions = {act("X", "Check", api::ActionKind::kCheck), act("B50", "Bet 50", api::ActionKind::kBet)};
  n.seats = {{0, "BB", "OOP"}, {1, "BTN", "IP"}};
  n.live_seats = {0, 1};
  n.flags.abstracted = abstracted;
  n.hand_space.variant = "plo4";
  n.hand_space.cards = 4;
  return n;
}

api::HandTableRow row(const char* key, const char* label, double reach, std::vector<double> freq, double ev,
                      bool leaf = false) {
  api::HandTableRow r;
  r.key = key;
  r.label = label;
  r.hands = 10;
  r.combos = reach;
  r.reach = reach;
  r.freq = std::move(freq);
  r.ev = ev;
  r.leaf = leaf;
  return r;
}

api::HandTablePage page(std::vector<api::HandTableRow> rows, double total_reach) {
  api::HandTablePage p;
  p.actions = {"X", "B50"};
  p.available = kFreqEv;
  p.rows = std::move(rows);
  p.total_rows = p.rows.size();
  p.totals.reach = total_reach;
  return p;
}

const PloCompareRow* find_row(const PloCompareModel& m, const std::string& label) {
  for (const auto& r : m.rows())
    if (r.label == label) return &r;
  return nullptr;
}

// A small 3-bet-pot PLO4 flop (SPR 1.5: exact PLO refuses single-raised-pot flops) with narrow ranges, so the
// stub's memory preflight stays far below any CI runner's RAM.
std::string plo4_3bp_flop_spot() {
  return R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "flop", "board": "Kh7d2c", "pot": 40},
    "seats": [
      {"id": "BB", "stack": 60, "committed": 20, "range": "AAQJ,QJT9,AsAd8h8c"},
      {"id": "BTN", "stack": 60, "committed": 20, "range": "KKT9,T987,7766"}
    ],
    "tree": {"kind": "sizes", "sizes": {
      "flop": [{"seat": "BB", "bet": "50%", "raise": "pot"}, {"seat": "BTN", "bet": "50%", "raise": "pot"}],
      "turn": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}],
      "river": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}]
    }}
  })";
}

// The derived_from of an exact solve of flop decision "DKh7d2c" (a blueprint rooted at that flop).
std::string link_json() {
  return json{{"kind", "hu_flop_projection"},
              {"solution_id", ""},
              {"path", "DKh7d2c"},
              {"root", "-"},
              {"board", "Kh7d2c"},
              {"seat_ids", {"BB", "BTN"}},
              {"translation", {{"prefix", "DKh7d2c"}, {"suit_map", {0, 1, 2, 3}}}}}
      .dump();
}

api::Progress wait_state(api::Job& job, api::JobState want, double timeout_s = 60.0) {
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    api::Progress p = job.progress(0);
    if (p.state == want || p.state == api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

struct StubSol {
  JobRef job;
  SolutionRef sol;
};

StubSol solve_stub(const char* engine) {
  StubSol out;
  api::Status st;
  out.job = JobRef(api::job_create(engine, st), gs_api_job_release);
  if (!out.job || !st.ok()) return out;
  api::EngineOptions eo{engine, 1, api::Performance::kBalanced, "{}"};
  if (!out.job->build(plo4_3bp_flop_spot(), eo).ok()) return out;
  if (wait_state(*out.job, api::JobState::kReady, 30.0).state != api::JobState::kReady) return out;
  api::Targets t;
  t.max_iterations = 2;
  out.job->go(t);
  if (wait_state(*out.job, api::JobState::kFinished, 30.0).state != api::JobState::kFinished) return out;
  out.sol = SolutionRef(out.job->solution(), gs_api_solution_release);
  return out;
}

api::NodeView nav(api::Solution& s, const std::string& path) {
  api::NodeQuery q;
  q.path = path;
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity;
  q.with_line = false;
  return s.navigate(q).node;
}

}  // namespace

// The join, the cells and the heat on hand-made pages.
TEST(app_pl7e_compare_model_join_and_cells) {
  api::HandTablePage b = page({row("made:set", "Set", 2, {0.2, 0.8}, 10), row("made:pair", "Pair", 6, {0.9, 0.1}, 3)}, 8);
  api::HandTablePage a = page({row("made:set", "Set", 2, {0.5, 0.5}, 12), row("made:air", "Air", 1, {1.0, 0.0}, 0)}, 3);
  PloComparePages pages;
  pages.before = b;
  pages.after = a;
  PloCompareModel m;
  NumberFormat f;
  m.set_appearance(ActionPalette{}, BandOrder::kAggressiveFirst, f);
  m.set_pages(node(true), node(false), pages);
  CHECK(m.valid());
  CHECK(m.columns().size() == 2);
  // Band order: the bet before the check (aggressive first); each column knows its index on both sides.
  CHECK(m.columns()[0].token == "B50" && m.columns()[0].before_action == 1 && m.columns()[0].after_action == 1);
  CHECK(m.columns()[1].token == "X" && m.columns()[1].before_action == 0);
  CHECK(m.rows().size() == 3);
  // Default: the largest absolute strategy shift first.
  CHECK(m.sort_key() == "shift" && m.sort_descending());
  CHECK(m.rows()[0].label == "Set");
  const PloCompareRow* set = find_row(m, "Set");
  CHECK(set && set->in_before && set->in_after);
  if (set) {
    CHECK(std::abs(set->shift - 0.3) < 1e-9 && set->shift_text == "30%");
    CHECK(set->range_before == "25.0%" && set->range_after == "66.7%");
    CHECK(set->actions.size() == 2);
    // Bet: 80% -> 50%, −30.0 points; Check: 20% -> 50%, +30.0 points.
    CHECK(set->actions[0].before == "80%" && set->actions[0].after == "50%" && set->actions[0].delta == "−30.0");
    CHECK(set->actions[1].delta == "+30.0" && std::abs(set->actions[1].delta_value - 30.0) < 1e-9);
    CHECK(set->ev.has_delta && std::abs(set->ev.delta_value - 2.0) < 1e-9 && set->ev.delta.starts_with("+"));
    // kEvDiff's diverging heat: symmetric scales around 0; the extremes are the ends of the scale.
    CHECK(m.freq_scale().kind == HeatScale::Kind::kDiverging && m.freq_scale().centre == 0.0);
    CHECK(std::abs(m.freq_scale().upper - 30.0) < 1e-9 && std::abs(m.freq_scale().lower + 30.0) < 1e-9);
    CHECK(std::abs(m.ev_scale().upper - 2.0) < 1e-9);
    CHECK(set->actions[1].heat == m.freq_scale().color(set->actions[1].delta_value));
    CHECK(set->actions[0].heat == m.freq_scale().color(set->actions[0].delta_value));
    CHECK(!(set->actions[0].heat == set->actions[1].heat));
  }
  const PloCompareRow* pair = find_row(m, "Pair");
  CHECK(pair && pair->in_before && !pair->in_after && pair->range_after == "–");
  if (pair) CHECK(!pair->actions[0].has_delta && pair->actions[0].after == "–" && pair->ev.delta == "–");
  const PloCompareRow* air = find_row(m, "Air");
  CHECK(air && !air->in_before && air->in_after && air->range_before == "–");
  // The blueprint side is bucketed (its node is abstracted): the caption shows.
  CHECK(m.caption() == PloCompareModel::kBlueprintCaption);
  CHECK(m.heading().starts_with("3 groups"));

  // Other orders.
  m.sort_by("label");
  CHECK(!m.sort_descending() && m.rows()[0].label == "Air" && m.rows()[2].label == "Set");
  m.sort_by("label");
  CHECK(m.sort_descending() && m.rows()[0].label == "Set");
  m.sort_by("range");  // the after side's share where the row has one: Pair 75% (before only), Set 66.7%, Air 33.3%
  CHECK(m.sort_descending() && m.rows()[0].label == "Pair" && m.rows()[1].label == "Set");
  m.sort_by("freq:1");  // the check's change: Set +30 first, rows without it last
  CHECK(m.rows()[0].label == "Set");
  m.sort_by("freq:1");
  CHECK(!m.sort_descending() && m.rows()[0].label == "Set");  // the only row with that value
  m.sort_by("ev");
  CHECK(m.rows()[0].label == "Set");

  // TSV: a header and one line per row.
  const std::string tsv = m.tsv();
  CHECK(tsv.starts_with("Hand\t%Rng Blueprint\t%Rng Exact\t"));
  CHECK(std::count(tsv.begin(), tsv.end(), '\n') == 4);

  // An exact (not bucketed) blueprint side: no caption.
  PloCompareModel m2;
  m2.set_pages(node(false), node(false), pages);
  CHECK(m2.caption().empty());
  // A row with a bucket on the before side marks it bucketed too.
  pages.before.rows[0].bucket = 3;
  m2.set_pages(node(false), node(false), pages);
  CHECK(m2.caption() == PloCompareModel::kBlueprintCaption);

  // A failed side: invalid, no rows, the status kept.
  pages.status = {api::Code::kNotFound, "gone", "x"};
  m2.set_pages(node(false), node(false), pages);
  CHECK(!m2.valid() && m2.rows().empty() && m2.status().code == api::Code::kNotFound);
}

// Leaf rows (the "hand" level) join by their cards in the blueprint's suits; actions only one side has.
TEST(app_pl7e_compare_model_suits_and_actions) {
  // Blueprint suit -> exact suit: spades <-> diamonds (c=0, d=1, h=2, s=3).
  const std::array<uint8_t, 4> map{0, 3, 2, 1};
  api::HandTablePage b = page({row("hand:11", "AsAhKsKh", 1, {0.4, 0.6}, 5, true)}, 1);
  api::HandTablePage a = page({row("hand:97", "AhAdKhKd", 1, {0.1, 0.9}, 6, true)}, 1);
  a.actions = {"X", "B50", "B100"};  // the exact solve has a size the blueprint lacks
  a.rows[0].freq = {0.1, 0.6, 0.3};
  PloComparePages pages{{}, b, a};
  api::NodeView an = node(false);
  an.header.actions.push_back(act("B100", "Bet 100", api::ActionKind::kBet));
  PloCompareModel m;
  m.set_pages(node(true), an, pages, "Blueprint", "Exact", map);
  CHECK(m.rows().size() == 1);
  if (m.rows().size() == 1) {
    const auto& r = m.rows()[0];
    CHECK(r.in_before && r.in_after && r.label == "AsAhKsKh");
    CHECK(m.columns().size() == 3);
    // The blueprint does not have B100: it plays it 0% there.
    for (size_t i = 0; i < m.columns().size(); ++i) {
      if (m.columns()[i].token != "B100") continue;
      CHECK(m.columns()[i].before_action == -1 && m.columns()[i].after_action == 2);
      CHECK(r.actions[i].before == "0%" && r.actions[i].after == "30%" && r.actions[i].delta == "+30.0");
    }
  }
  // Without the map the two hands are different rows.
  m.set_pages(node(true), an, pages);
  CHECK(m.rows().size() == 2);
}

// The gating helper and the Compare Nodes reason.
TEST(app_pl7e_compare_gating) {
  CHECK(std::string(kPloCompareNodesReason) ==
        "Compare Nodes compares a node before and after node locks; this engine does not support node locks.");
  CHECK(plo_compare_blueprint_applies(true, false, false));  // hold'em: as before
  CHECK(plo_compare_blueprint_applies(true, true, true));    // PLO with hand tables
  CHECK(!plo_compare_blueprint_applies(true, true, false));
  CHECK(!plo_compare_blueprint_applies(false, true, true));
  CHECK(!plo_compare_blueprint_applies(false, false, false));
  // The one-side query: the top level of the chain with strategy and EV.
  PloCompareQuery q;
  q.chain = {"made", "draw"};
  q.within = "made:set";
  q.filter = "flag:nuts";
  const api::HandTableQuery h = plo_compare_hand_query("X/B20", 1, q);
  CHECK(h.path == "X/B20" && h.seat == 1 && h.group_by == q.chain && h.within == "made:set");
  CHECK(h.filter == "flag:nuts" && h.limit == kPloCompareRowLimit && h.offset == 0 && h.fields == kFreqEv);
}

// Both stub engines answer the same query; the blueprint side is bucketed.
TEST(app_pl7e_compare_stub_engines) {
  StubSol ex = solve_stub("hu_postflop_omaha_stub");
  StubSol bp = solve_stub("hu_postflop_omaha_stub_blueprint");
  CHECK(ex.sol && bp.sol);
  if (!ex.sol || !bp.sol) return;
  const api::NodeView xn = nav(*ex.sol, "-");
  const api::NodeView bn = nav(*bp.sol, "-");
  CHECK(xn.status.ok() && bn.status.ok() && bn.flags.abstracted && !xn.flags.abstracted);
  PloCompareQuery q;
  q.chain = {"made", "draw", "hand"};
  const PloComparePages pages = fetch_plo_compare(*bp.sol, "-", -1, *ex.sol, "-", -1, q);
  CHECK(pages.status.ok() && !pages.before.rows.empty() && !pages.after.rows.empty());
  CHECK(pages.before.actions == pages.after.actions && !pages.before.actions.empty());
  PloCompareModel m;
  m.set_pages(bn, xn, pages);
  CHECK(m.valid() && !m.rows().empty() && m.columns().size() == pages.after.actions.size());
  CHECK(m.caption() == PloCompareModel::kBlueprintCaption);
  // The same hands on both sides: every made class is in both, with a strategy change and an EV change.
  bool any_shift = false;
  for (const auto& r : m.rows()) {
    CHECK(r.in_before && r.in_after);
    CHECK(r.ev.has_delta);
    for (const auto& c : r.actions) CHECK(c.has_delta);
    any_shift = any_shift || r.shift > 0.001;
  }
  CHECK(any_shift);  // the blueprint's bucketed strategies differ from the exact solve's
  for (size_t i = 1; i < m.rows().size(); ++i) CHECK(m.rows()[i - 1].shift >= m.rows()[i].shift);

  // The same filter on both sides narrows both.
  PloCompareQuery qf = q;
  qf.filter = "made:overpair";  // the actor (BB) holds AAQJ / AsAd8h8c overpairs
  const PloComparePages fp = fetch_plo_compare(*bp.sol, "-", -1, *ex.sol, "-", -1, qf);
  CHECK(fp.status.ok() && fp.before.totals.hands < pages.before.totals.hands &&
        fp.after.totals.hands < pages.after.totals.hands && fp.before.totals.hands == fp.after.totals.hands);

  // The other seat: no actions, EV only.
  const PloComparePages ip = fetch_plo_compare(*bp.sol, "-", 1, *ex.sol, "-", 1, q);
  CHECK(ip.status.ok() && ip.before.actions.empty() && ip.after.actions.empty());
  PloCompareModel mi;
  mi.set_pages(bn, xn, ip);
  CHECK(mi.valid() && mi.columns().empty() && !mi.rows().empty() && mi.rows()[0].ev.has_delta);

  // A bad chain fails on both sides with the engine's status.
  PloCompareQuery bad = q;
  bad.chain = {"nonsense"};
  CHECK(!fetch_plo_compare(*bp.sol, "-", -1, *ex.sol, "-", -1, bad).status.ok());

  // A range-level node from the tables alone (a blueprint without node views at a path).
  const api::NodeView rn = plo_range_node(*bp.sol, "-", two_seat_view(xn));
  CHECK(rn.status.ok() && rn.flags.abstracted && rn.values_estimated && rn.header.path == "-");
  CHECK(rn.seat_ev.size() == 2 && rn.action_freq.size() == xn.header.actions.size());
  double sum = 0;
  for (double x : rn.action_freq) sum += x;
  CHECK(std::abs(sum - 1.0) < 1e-3);
  CHECK(std::isfinite(rn.seat_ev[0]) && std::isfinite(rn.seat_ev[1]) && rn.seat_combos[0] > 0);
  // Its seat and action deltas against the exact node, as Compare Nodes shows them.
  CompareNodesModel cm;
  cm.set_nodes(rn, xn, "Blueprint", "Exact");
  CHECK(cm.valid() && cm.seat_deltas().size() == 2 && cm.action_deltas().size() == xn.header.actions.size());
}

// AppModel: Compare with Blueprint for a PLO exact window linked to a PLO blueprint window.
TEST(app_pl7e_compare_app_model) {
  test::TempDir tmp("pl7e_compare");
  ManualPoster ui;
  AppPaths paths = AppPaths::under(tmp / "config");
  paths.templates_dir = test::source_path("schemas/examples");
  AppModel app(paths, ui.poster(), "hu_postflop_omaha_stub");
  app.load();
  auto tick = [&] {
    ui.drain();
    for (Workspace* w : app.windows()) w->tick();
    ui.drain();
  };
  auto until = [&](double s, const std::function<bool()>& pred) {
    return test::wait_until(s, [&] {
      tick();
      return pred();
    });
  };
  auto open = [&](const char* engine, const char* engine_json = "{}") -> Workspace* {
    SpotDocument d;
    d.spot_json = plo4_3bp_flop_spot();
    d.engine = SpotDocument::Engine{engine, 1, api::Performance::kBalanced, engine_json};
    Workspace* w = app.new_window(std::move(d));
    if (!w) return nullptr;
    if (!w->perform("tree.build").status.ok()) return nullptr;
    if (!until(30, [&] { return w->job().state() == api::JobState::kReady; })) return nullptr;
    w->perform("solver.go");
    if (!until(30, [&] { return w->job().state() == api::JobState::kFinished; })) return nullptr;
    w->perform("view.tab.browser");
    if (!until(30, [&] { return w->browser().snapshot() && !w->browser().loading(); })) return nullptr;
    return w;
  };
  Workspace* ex = open("hu_postflop_omaha_stub");
  Workspace* bp = open("hu_postflop_omaha_stub_blueprint");
  CHECK(ex && bp);
  if (!ex || !bp) return;
  CHECK(ex->engine_id() == "hu_postflop_omaha_stub" && bp->engine_id() == "hu_postflop_omaha_stub_blueprint");
  CHECK(ex->omaha() && ex->browser().is_omaha() && ex->browser().supports_hand_tables());

  // No link yet: refused.
  bool called = false;
  AppModel::CrossCompare cc;
  auto done = [&](const AppModel::CrossCompare& c) {
    called = true;
    cc = c;
  };
  app.compare_with_blueprint(*ex, done);
  CHECK(called && !cc.status.ok() && !cc.plo);

  ExactLink link;
  link.derived_from_json = link_json();
  link.link_json = link.derived_from_json;
  link.blueprint = bp;
  link.blueprint_title = "PLO4 blueprint";
  ex->set_exact_link(link);
  CHECK(plo_compare_blueprint_applies(ex->exact_link().has_value(), ex->omaha(), ex->browser().supports_hand_tables()));

  // The node's default chain (no hand view given).
  called = false;
  app.compare_with_blueprint(*ex, done);
  CHECK(until(30, [&] { return called; }));
  CHECK(cc.status.ok() && cc.plo);
  const auto caps = ex->capabilities();
  CHECK(cc.plo_query.chain == default_plo_chain(ex->browser().snapshot()->node(), caps ? &*caps : nullptr));
  CHECK(cc.before_path == "-" && cc.after_path == "-");  // the blueprint is rooted at the linked flop
  CHECK(cc.before_label == "Blueprint" && cc.after_label == "Exact");
  CHECK(cc.before.status.ok() && cc.before.flags.abstracted && cc.after.status.ok());
  CHECK(cc.before_source == bp->browser().source() && cc.after_source == ex->browser().source());
  CHECK(!cc.plo_pages.before.rows.empty() && !cc.plo_pages.after.rows.empty());
  PloCompareModel m;
  m.set_pages(cc.before, cc.after, cc.plo_pages, cc.before_label, cc.after_label, cc.suit_map);
  CHECK(m.valid() && !m.rows().empty() && m.caption() == PloCompareModel::kBlueprintCaption);
  // The range-level summary of Compare Nodes works on the PLO nodes as they are.
  CompareNodesModel cm;
  cm.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
  CHECK(cm.valid() && cm.seat_deltas().size() == 2 && !cm.action_deltas().empty());

  // The hand view's chain and filter, at a node below the root: the path translates, both sides filter alike.
  const std::string child = cc.after.header.actions.empty() ? "" : cc.after.header.actions[0].token;
  CHECK(!child.empty());
  ex->browser().go_to(child);
  CHECK(until(30, [&] {
    const auto* s = ex->browser().snapshot();
    return s && !ex->browser().loading() && s->node().header.path == child;
  }));
  PloCompareQuery q;
  q.chain = {"draw", "hand"};
  q.filter = "made:set";  // the actor after a check (BTN) holds KKT9 / 7766 sets
  called = false;
  app.compare_with_blueprint(*ex, q, done);
  CHECK(until(30, [&] { return called; }));
  CHECK(cc.status.ok() && cc.plo && cc.before_path == child && cc.after_path == child);
  CHECK(cc.plo_query == q && cc.before.header.path == child && cc.after.header.path == child);
  CHECK(cc.plo_pages.before.totals.hands == cc.plo_pages.after.totals.hands);
  CHECK(cc.plo_pages.after.totals.hands > 0);

  CHECK(cc.before_seats == std::vector<int>({0, 1}) && cc.after_seats == std::vector<int>({0, 1}));

  // A blueprint with node views at its root only (as every PLO4 blueprint's postflop): below the root its
  // range-level node comes from the tables, over each seat's whole range whatever the hand view's scope and filter.
  Workspace* bp2 = open("hu_postflop_omaha_stub_blueprint", R"({"root_node_views_only":true})");
  CHECK(bp2 != nullptr);
  if (!bp2) return;
  {
    api::NodeQuery nq;
    nq.path = child;
    nq.with_line = false;
    CHECK(!bp2->browser().source()->navigate(nq).node.status.ok());  // no node view there
  }
  link.blueprint = bp2;
  ex->set_exact_link(link);
  const api::Solution& bsol = *bp2->browser().source();
  auto totals = [&](int seat) {
    api::HandTableQuery h;
    h.path = child;
    h.seat = seat;
    h.limit = 1;
    h.fields = kFreqEv | uint32_t(api::HandTableField::kEquity);
    return bsol.query_hands(h);
  };
  const api::HandTablePage t0 = totals(0), t1 = totals(1);
  CHECK(t0.status.ok() && t1.status.ok() && t0.totals.combos > 0 && t1.totals.combos > 0);
  // A drill-down scope the other seat (BB, not to act after the check) does not hold: a key of the actor's top
  // level that seat 0's top level lacks.
  std::string scope;
  {
    api::HandTableQuery h;
    h.path = child;
    h.group_by = {"made"};
    h.limit = 200;
    h.seat = 1;
    const api::HandTablePage actor = bsol.query_hands(h);
    h.seat = 0;
    const api::HandTablePage other = bsol.query_hands(h);
    for (const auto& r : actor.rows) {
      bool in_other = false;
      for (const auto& o : other.rows) in_other = in_other || o.key == r.key;
      if (!in_other && scope.empty()) scope = r.key;
    }
  }
  CHECK(!scope.empty());
  auto check_range_node = [&](const AppModel::CrossCompare& c, const char* what) {
    if (!c.status.ok()) std::fprintf(stderr, "  %s: %s at %s\n", what, c.status.message.c_str(), c.status.location.c_str());
    CHECK(c.status.ok());
    CHECK(c.plo && c.before.status.ok() && c.before.flags.abstracted && c.before.header.path == child);
    CHECK(c.before_seats == std::vector<int>({0, 1}));
    CHECK(c.before.seat_combos.size() == 2);
    if (c.before.seat_combos.size() == 2) {
      // The whole ranges, not the scope's or the filter's hands.
      CHECK(std::abs(c.before.seat_combos[0] - t0.totals.combos) < 1e-9);
      CHECK(std::abs(c.before.seat_combos[1] - t1.totals.combos) < 1e-9);
    }
    // EV only where the tables give it (both seats); the stub's flop pages have no equity: "–", not 0%.
    const bool ev = (t0.available & uint32_t(api::HandTableField::kEv)) && (t1.available & uint32_t(api::HandTableField::kEv));
    const bool eq = (t0.available & uint32_t(api::HandTableField::kEquity)) &&
                    (t1.available & uint32_t(api::HandTableField::kEquity));
    CHECK(c.before.seat_ev.size() == (ev ? 2u : 0u) && c.before.seat_equity.size() == (eq ? 2u : 0u));
    if (ev && c.before.seat_ev.size() == 2) CHECK(std::abs(c.before.seat_ev[1] - t1.totals.ev) < 1e-9);
    // The actor's (BTN, row 1) frequencies over its whole range.
    CHECK(c.before.header.actor == 1 && c.before.action_freq.size() == c.before.header.actions.size());
    for (size_t j = 0; j < c.before.action_freq.size(); ++j)
      for (size_t i = 0; i < t1.actions.size() && i < t1.totals.freq.size(); ++i)
        if (t1.actions[i] == c.before.header.actions[j].token)
          CHECK(std::abs(c.before.action_freq[j] - t1.totals.freq[i]) < 1e-9);
    CompareNodesModel m2;
    m2.set_nodes(c.before, c.after, c.before_label, c.after_label);
    CHECK(m2.valid() && m2.seat_deltas().size() == 2);
    if (!eq && m2.seat_deltas().size() == 2) CHECK(m2.seat_deltas()[0].before_eq == "–");
  };
  PloCompareQuery qs;
  qs.chain = {"made", "draw", "hand"};
  qs.within = scope;
  called = false;
  app.compare_with_blueprint(*ex, qs, done);
  CHECK(until(30, [&] { return called; }));
  check_range_node(cc, "drill-down");
  CHECK(!cc.plo_pages.before.rows.empty() && !cc.plo_pages.after.rows.empty());
  PloCompareQuery qf2;
  qf2.chain = {"made", "draw", "hand"};
  qf2.filter = "made:set";
  called = false;
  app.compare_with_blueprint(*ex, qf2, done);
  CHECK(until(30, [&] { return called; }));
  check_range_node(cc, "filter");
  // The table is filtered alike on both sides.
  CHECK(cc.plo_pages.before.totals.hands == cc.plo_pages.after.totals.hands && cc.plo_pages.after.totals.hands > 0);
  // A link naming a seat the blueprint does not have: refused, not read from another seat.
  ExactLink bad_link = link;
  {
    json j = json::parse(link.link_json);
    j["seat_ids"] = json::array({"BB", "CO"});
    bad_link.link_json = j.dump();
  }
  bad_link.derived_from_json = bad_link.link_json;
  ex->set_exact_link(bad_link);
  called = false;
  app.compare_with_blueprint(*ex, qf2, done);
  CHECK(until(30, [&] { return called; }));
  CHECK(!cc.status.ok() && cc.status.code == api::Code::kNotFound && cc.status.message.find("CO") != std::string::npos);
  ex->set_exact_link(link);
  app.close_window(bp2);

  // The blueprint window closed: "open the blueprint first".
  link.blueprint = bp;
  ex->set_exact_link(link);
  app.close_window(bp);
  called = false;
  app.compare_with_blueprint(*ex, q, done);
  CHECK(until(30, [&] { return called; }));
  CHECK(!cc.status.ok() && cc.status.code == api::Code::kNotFound);
}

// Review fixes: the blueprint's own seat numbers (through the link's seat ids), and plo_range_node on them.
TEST(app_pl7e_compare_blueprint_seats) {
  api::NodeView shape = node(false);  // the exact solve's two-seat form: rows [BB, BTN] = seats {0, 1}
  const std::string six_max = json{{"seats", json::array({json{{"id", "UTG"}}, json{{"id", "HJ"}}, json{{"id", "CO"}},
                                                         json{{"id", "BTN"}}, json{{"id", "SB"}}, json{{"id", "BB"}}})}}
                                  .dump();
  api::Status st;
  CHECK(plo_blueprint_seats(shape, {"BB", "BTN"}, six_max, st) == std::vector<int>({5, 3}) && st.ok());
  // Without link ids: the exact seats' ids.
  CHECK(plo_blueprint_seats(shape, {}, six_max, st) == std::vector<int>({5, 3}) && st.ok());
  // A link id the blueprint lacks: refused.
  CHECK(plo_blueprint_seats(shape, {"BB", "MP"}, six_max, st).empty() && st.code == api::Code::kNotFound);
  // No ids on the blueprint side: the exact seat numbers.
  CHECK(plo_blueprint_seats(shape, {"BB", "BTN"}, "{}", st) == std::vector<int>({0, 1}) && st.ok());

  // On the stubs: a blueprint numbering its seats the other way round reads each row from its own seat.
  StubSol ex = solve_stub("hu_postflop_omaha_stub");
  StubSol bp = solve_stub("hu_postflop_omaha_stub_blueprint");
  CHECK(ex.sol && bp.sol);
  if (!ex.sol || !bp.sol) return;
  const api::NodeView xn = two_seat_view(nav(*ex.sol, "-"));
  auto seat_totals = [&](int seat) {
    api::HandTableQuery h;
    h.path = "-";
    h.seat = seat;
    h.limit = 1;
    h.fields = kFreqEv;
    return bp.sol->query_hands(h);
  };
  const api::HandTablePage s0 = seat_totals(0), s1 = seat_totals(1);
  CHECK(s0.status.ok() && s1.status.ok() && std::abs(s0.totals.combos - s1.totals.combos) > 1e-9);
  const api::NodeView swapped = plo_range_node(*bp.sol, "-", xn, {1, 0});
  CHECK(swapped.status.ok() && swapped.seats.size() == 2);
  if (swapped.seats.size() == 2 && swapped.seat_combos.size() == 2) {
    CHECK(swapped.seats[0].index == 1 && swapped.seats[1].index == 0);
    CHECK(swapped.live_seats == api::I32Vec({1, 0}));
    CHECK(std::abs(swapped.seat_combos[0] - s1.totals.combos) < 1e-9);
    CHECK(std::abs(swapped.seat_combos[1] - s0.totals.combos) < 1e-9);
    CHECK(swapped.header.actor == 0);  // the exact node's actor row is kept
  }
  // Compare Nodes takes the node as it is (rows already [OOP, IP]).
  CompareNodesModel cm;
  cm.set_nodes(swapped, xn, "Blueprint", "Exact");
  CHECK(cm.valid() && cm.before().seats.size() == 2 && cm.before().seats[0].index == 1 && cm.seat_deltas().size() == 2);
}

// Review fixes: a suit named in the filter is carried to the blueprint's suits.
TEST(app_pl7e_compare_filter_suits) {
  const std::array<uint8_t, 4> id{0, 1, 2, 3};
  const std::array<uint8_t, 4> swap{1, 0, 3, 2};  // c <-> d, h <-> s
  CHECK(plo_filter_in_suits("Ah***", id) == "Ah***");
  CHECK(plo_filter_in_suits("Ah***", swap) == "As***");
  CHECK(plo_filter_in_suits("ssxx", swap) == "hhxx");      // a suit alone; the suit variables kept
  CHECK(plo_filter_in_suits("AA$ds", swap) == "AA$ds");    // a macro names no suit
  CHECK(plo_filter_in_suits("AA**:$ss", swap) == "AA**:$ss");
  // Outer grammar: only the braced PL2 parts; keys ("made:top_set", "set") untouched.
  CHECK(plo_filter_in_suits("made:top_set && {Ah***:$ds}", swap) == "made:top_set && {As***:$ds}");
  CHECK(plo_filter_in_suits("set || {Kc**}", swap) == "set || {Kd**}");
  CHECK(plo_filter_in_suits("made:top_set", swap) == "made:top_set");
  CHECK(plo_filter_in_suits("", swap).empty());
  // A text the parser refuses comes back as it is (both sides refuse it alike).
  CHECK(plo_filter_in_suits("Ah*** &&", swap) == "Ah*** &&");
  // The query: filter and custom group expressions moved, chain and scope kept.
  PloCompareQuery q;
  q.chain = {"made", "hand"};
  q.within = "made:flush";
  q.filter = "{Ah***}";
  q.custom_groups = {{"nut blocker", "Ah***"}};
  const PloCompareQuery b = plo_query_in_suits(q, swap);
  CHECK(b.chain == q.chain && b.within == q.within && b.filter == "{As***}");
  CHECK(b.custom_groups.size() == 1 && b.custom_groups[0].expr == "As***" && b.custom_groups[0].name == "nut blocker");
}

// Review fixes: a page cut at the row limit does not make rows look one-sided.
TEST(app_pl7e_compare_model_truncated) {
  api::HandTablePage b = page({row("k:a", "A", 5, {0.5, 0.5}, 1), row("k:b", "B", 4, {0.5, 0.5}, 1)}, 20);
  api::HandTablePage a = page({row("k:a", "A", 5, {0.7, 0.3}, 1), row("k:c", "C", 1, {0.5, 0.5}, 1)}, 6);
  b.total_rows = 9;  // the blueprint's page holds 2 of its 9 rows
  PloComparePages pages{{}, b, a};
  PloCompareModel m;
  m.set_pages(node(true), node(false), pages);
  CHECK(m.valid() && m.truncated() && m.total_groups() == 9);
  // C (only in the exact page) may be past the blueprint's cut: left out. B is surely blueprint-only (the exact page
  // is complete): kept.
  CHECK(find_row(m, "A") && find_row(m, "B") && !find_row(m, "C") && m.rows().size() == 2);
  CHECK(m.heading().starts_with("2 of 9 groups (the first 5,000 by reach of each side)"));
  // Complete pages: every row, a plain heading.
  pages.before.total_rows = 2;
  m.set_pages(node(true), node(false), pages);
  CHECK(!m.truncated() && m.rows().size() == 3 && m.heading().starts_with("3 groups ·"));
}

// One real hu_postflop_omaha turn spot (narrow ranges, far below 300 MB) against the stub blueprint of the same spot
// with node views at the root only: the joined table and the range-level node below the root.
TEST(app_pl7e_compare_real_turn) {
  const std::string spot = R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "turn", "board": "Kh7d2c9s", "pot": 40},
    "seats": [
      {"id": "BB", "stack": 60, "committed": 20, "range": "AAQJ,QJT9,AsAd8h8c"},
      {"id": "BTN", "stack": 60, "committed": 20, "range": "KKT9,T987,7766"}
    ],
    "tree": {"kind": "sizes", "sizes": {
      "turn": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}],
      "river": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}]
    }}
  })";
  auto solve = [&](const char* engine, const char* engine_json, uint32_t iters) {
    StubSol out;
    api::Status st;
    out.job = JobRef(api::job_create(engine, st), gs_api_job_release);
    if (!out.job || !st.ok()) return out;
    api::EngineOptions eo{engine, 2, api::Performance::kBalanced, engine_json};
    if (!out.job->build(spot, eo).ok()) return out;
    if (wait_state(*out.job, api::JobState::kReady, 60.0).state != api::JobState::kReady) return out;
    api::Targets t;
    t.max_iterations = iters;
    out.job->go(t);
    if (wait_state(*out.job, api::JobState::kFinished, 120.0).state != api::JobState::kFinished) return out;
    out.sol = SolutionRef(out.job->solution(), gs_api_solution_release);
    return out;
  };
  StubSol ex = solve("hu_postflop_omaha", "{}", 20);
  StubSol bp = solve("hu_postflop_omaha_stub_blueprint", R"({"root_node_views_only":true})", 2);
  CHECK(ex.sol && bp.sol);
  if (!ex.sol || !bp.sol) return;
  CHECK(ex.sol->memory_bytes() < 300ull * 1000 * 1000);
  const api::NodeView xn = nav(*ex.sol, "-");
  CHECK(xn.status.ok() && !xn.header.actions.empty());
  if (xn.header.actions.empty()) return;
  PloCompareQuery q;
  q.chain = {"made", "draw", "hand"};
  const PloComparePages pages = fetch_plo_compare(*bp.sol, "-", -1, *ex.sol, "-", -1, q);
  CHECK(pages.status.ok() && pages.before.totals.hands == pages.after.totals.hands && pages.after.totals.hands > 0);
  PloCompareModel m;
  m.set_pages(nav(*bp.sol, "-"), xn, pages);
  CHECK(m.valid() && !m.rows().empty() && !m.truncated());
  for (const auto& r : m.rows()) CHECK(r.in_before && r.in_after);
  // Below the root (after the first action): the blueprint has no node view; its range-level node from the tables.
  const std::string child = xn.header.actions[0].token;
  const api::NodeView xc = two_seat_view(nav(*ex.sol, child));
  CHECK(xc.status.ok());
  CHECK(!nav(*bp.sol, child).status.ok());
  api::Status st;
  const std::vector<int> seats = plo_blueprint_seats(xc, {"BB", "BTN"}, bp.sol->spot_json(), st);
  CHECK(st.ok() && seats == std::vector<int>({0, 1}));
  const api::NodeView rn = plo_range_node(*bp.sol, child, xc, seats);
  CHECK(rn.status.ok() && rn.seat_combos.size() == 2 && rn.seat_combos[0] > 0 && rn.seat_combos[1] > 0);
  CompareNodesModel cm;
  cm.set_nodes(rn, xc, "Blueprint", "Exact");
  CHECK(cm.valid() && cm.seat_deltas().size() == 2);
  const PloComparePages cp = fetch_plo_compare(*bp.sol, child, -1, *ex.sol, child, -1, q);
  CHECK(cp.status.ok() && !cp.after.rows.empty() && !cp.before.rows.empty());
  PloCompareModel mc;
  mc.set_pages(rn, xc, cp);
  CHECK(mc.valid() && !mc.rows().empty() && !mc.columns().empty());
}
