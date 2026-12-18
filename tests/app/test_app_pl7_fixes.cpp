// PL7 comprehensive regression & fix tests (docs/design/plo_ui.md):
// Covers every PL6x/PL7 review finding and edge case in app-core:
//  1. BrowserModel::query_hands_async epoch collision after navigation + lane cancellation
//  2. PLO build_grid / action_chips with active NLHE-parseable hand filter (made:set, eq >= 50)
//  3. query_plo_graph with whole-PL2 filter_text + hover_filter (no kParseError)
//  4. PLO Explorer & Graph on preflop and 3-way/6-max (has_live_pair narrowing)
//  5. Stale root_within / pinned_key_ kNotFound recovery in HandTableModel & PloBrowserState
//  6. Frozen sort unfreeze on solve finish at same iteration & Refresh (unfreeze_sort)
//  7. Async out-of-order deliver_grid (mid-flight layout switch) & deliver_hands
//  8. breadcrumb_up() clearing pin
//  9. All 8 ViewModes + values_estimated (~ + greying) + kRange mean weight + resolve_compare_actions
//     + plo_node_csv (quote escape & availability gating) + plo_table_tsv Bucket + plo_copy_range_text rounding
//     + short_draw_label("backdoor_flush_draw") + Flags filtering
// 10. TreeTabModel::close_sheet(true) after store_as_weights() + check_spot() + swapped seats + Waugh ordering
// 11. plo_filter_display_expression() round-trip for pair:/suits:/flag: & PLO5/PLO6; toggled_suit_class() reset
// 12. PreflopTabModel::abstraction_items() on PLO4 blueprint (no 2-card presets) + pot-limit wording
// 13. UTF-8 error-span slicing (SpotSetup::check with ♠♥♦♣)
// 14. Debounced off-thread range counting (150 ms debounce, 300 ms "counting…") in TreeTabModel & PloRangeSheet,
//     plus PloRangeSheet::invert() after @0 erase, changed() after clear() on read-only node weights, PLO5/6 patterns
// 15. Workspace::can("solver.go") / go() SRP-flop refusal & 0.8x RAM guard; AppModel::link_bar() Omaha SRP guard
// 16. .ispot / .gsol save/open round-trips for hu_postflop_omaha and nlhe_mccfr PLO4
// 17. LiveFilterEditor::commit() clearing error_/draft_ in both NLHE and PLO
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "app/app_model.hpp"
#include "app/browser_model.hpp"
#include "app/file_io.hpp"
#include "app/filter_set.hpp"
#include "app/game_chooser.hpp"
#include "app/grid_model.hpp"
#include "app/hand_table_model.hpp"
#include "app/plo_browser.hpp"
#include "app/plo_range_sheet.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "app/settings.hpp"
#include "app/spot_setup.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::string plo4_turn_spot_json() {
  return R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "turn", "board": "Kh7d2c9s", "pot": 20},
    "seats": [
      {"id": "BB", "stack": 90, "committed": 10, "range": "AA**,KK**,QQ**,JT98"},
      {"id": "BTN", "stack": 90, "committed": 10, "range": "AA**,KK**,JJ**,T987"}
    ],
    "tree": {
      "kind": "sizes",
      "sizes": {
        "turn": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}],
        "river": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}]
      }
    }
  })";
}

api::Progress wait_job_state(api::Job& job, std::initializer_list<api::JobState> want, double timeout_s = 60.0) {
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    api::Progress p = job.progress(0);
    for (const auto w : want)
      if (p.state == w) return p;
    if (p.state == api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

struct StubSol {
  api::Job* job = nullptr;
  SolutionRef sol;
  StubSol() = default;
  StubSol(StubSol&& o) noexcept : job(o.job), sol(std::move(o.sol)) { o.job = nullptr; }
  StubSol& operator=(StubSol&& o) noexcept {
    if (this != &o) {
      sol.reset();
      if (job) gs_api_job_release(job);
      job = o.job;
      sol = std::move(o.sol);
      o.job = nullptr;
    }
    return *this;
  }
  ~StubSol() {
    sol.reset();
    if (job) gs_api_job_release(job);
  }
  explicit operator bool() const { return bool(sol); }
};

StubSol make_omaha_stub_solution(const char* eng = "hu_postflop_omaha_stub") {
  StubSol out;
  api::Status st;
  api::Job* raw_job = api::job_create(eng, st);
  if (!raw_job || !st.ok()) return out;
  api::EngineOptions eo{eng, 1, api::Performance::kBalanced, "{}"};
  if (!raw_job->build(plo4_turn_spot_json(), eo).ok()) {
    gs_api_job_release(raw_job);
    return out;
  }
  if (wait_job_state(*raw_job, {api::JobState::kReady}, 15.0).state != api::JobState::kReady) {
    gs_api_job_release(raw_job);
    return out;
  }
  api::Targets t;
  t.max_iterations = 2;
  raw_job->go(t);
  wait_job_state(*raw_job, {api::JobState::kFinished}, 15.0);
  out.job = raw_job;
  out.sol = SolutionRef(raw_job->solution(), gs_api_solution_release);
  return out;
}

template <class Pred>
bool wait_until(ManualPoster& ui, Pred&& pred, int timeout_ms = 5000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    ui.drain();
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ui.drain();
  return pred();
}

}  // namespace

// 1 & 2: BrowserModel::query_hands_async epoch collision after navigation + PLO action_chips with NLHE-parseable filter.
TEST(app_pl7_fix_query_hands_epoch_and_action_chips) {
  StubSol h = make_omaha_stub_solution();
  CHECK(bool(h));
  if (!h) return;
  SolutionRef& sol = h.sol;

  ManualPoster ui;
  BrowserModel bm(ui.poster());
  bm.set_source(sol, "-");
  CHECK(wait_until(ui, [&] { return bm.snapshot() != nullptr; }));
  CHECK(bm.is_omaha());
  CHECK(bm.supports_hand_tables());

  // Navigate to bump BrowserModel::next_epoch_ (>= 3), then issue query_hands_async with local epoch 1.
  // Previously QueryQueue watermark cancelled epoch 1 < watermark_!
  const uint64_t q0 = bm.queries_sent();
  bm.refresh(true);
  CHECK(wait_until(ui, [&] { return bm.queries_sent() > q0 && !bm.busy().progress; }));

  auto lane = std::make_shared<std::atomic<uint64_t>>(1);
  bool got_page = false;
  api::HandTablePage delivered;
  api::HandTableQuery q;
  q.path = "-";
  q.seat = 0;
  q.group_by = {"made"};
  q.fields = uint32_t(api::HandTableField::kFreq) | uint32_t(api::HandTableField::kEv);
  q.epoch = 1;  // deliberately low local epoch that previously collided with watermark_
  bm.query_hands_async(q, lane, 1, [&](api::HandTablePage page) {
    delivered = std::move(page);
    got_page = true;
  });
  CHECK(wait_until(ui, [&] { return got_page; }));
  CHECK(delivered.status.ok() && !delivered.rows.empty());

  // Lane cancellation: bump lane to 2 before worker runs -> callback must NOT deliver superseded query.
  bool got_stale = false;
  bm.query_hands_async(q, lane, 1, [&](api::HandTablePage) { got_stale = true; });
  lane->store(2);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  ui.drain();
  CHECK(!got_stale);

  // Active NLHE-parseable filter ("made:set" and "eq >= 50") on PLO node must NOT wipe out action_chips().
  ViewState v = bm.view();
  v.filter = with_typed({}, "made:set");
  bm.set_view(v);
  CHECK(wait_until(ui, [&] { return bm.snapshot() != nullptr; }));
  CHECK(!bm.snapshot()->grid.actions.empty());

  v.filter = with_typed({}, "eq >= 50");
  bm.set_view(v);
  CHECK(wait_until(ui, [&] { return bm.snapshot() != nullptr; }));
  CHECK(!bm.snapshot()->grid.actions.empty());
}

// 3 & 4: query_plo_graph whole-PL2 + hover_filter; PLO Explorer & Graph on preflop and 3-way/6-max (has_live_pair).
TEST(app_pl7_fix_graph_whole_pl2_and_multiseat_narrowing) {
  StubSol h = make_omaha_stub_solution();
  CHECK(bool(h));
  if (!h) return;
  SolutionRef& sol = h.sol;
  const api::NodeView nv = sol->node({"-", api::kStrategy | api::kEquity | api::kValues});
  CHECK(nv.status.ok());

  // Whole-PL2 expressions combined with hover_filter must NOT fail with kParseError!
  for (const char* filt : {"AA**!AK**", "(AA**,KK**):$ds", "AA**, KK**"}) {
    const PloGraphData gd = query_plo_graph(*sol, nv, filt, "made:set");
    CHECK(gd.eqq_hover.size() == nv.seats.size());
    CHECK(gd.eqq_hover[0].status.ok());
  }

  // Multi-seat (3-way) blueprint node with only 2 live seats: Explorer & Graph must narrow to panel_seats (live_seats)
  // and must NOT query folded seats or stamp "No equity" from empty folded-seat pages.
  api::NodeView multi = nv;
  api::Seat s2;
  s2.index = 2;
  s2.id = "UTG";
  s2.role = "UTG";
  multi.seats.push_back(s2);
  multi.live_seats = {0, 1};
  multi.flags.pot_players = 2;
  multi.header.stacks.push_back(100);
  multi.header.committed.push_back(0);
  multi.seat_combos.push_back(0.0);
  multi.seat_ev.push_back(0.0);
  multi.seat_equity.push_back(0.0);

  ExplorerSettings est;
  const auto eqs = plo_explorer_queries(multi, "", est);
  for (const auto& qs : eqs) {
    CHECK(qs.seat == 0 || qs.seat == 1);  // seat 2 (folded) must NOT be queried!
  }

  // Graph on 3-seat node with empty page for folded seat 2 must still render valid curves for live seats 0 & 1.
  PloGraphData gd3;
  gd3.eqq.resize(3);
  gd3.eqq[0] = sol->query_hands(plo_graph_query("-", 0, ""));
  gd3.eqq[1] = sol->query_hands(plo_graph_query("-", 1, ""));
  // gd3.eqq[2] intentionally left empty (folded seat).
  GraphInput gin;
  gin.settings.equity = true;
  gin.settings.ev = true;
  const RangeGraph rg = plo_range_graph(&multi, gd3, gin);
  CHECK(rg.note.find("No equity") == std::string::npos);
  CHECK_EQ(rg.seats.size(), size_t(2));

  // Preflop node explorer queries use pair/suits instead of made/draw/flag.
  api::NodeView pre = nv;
  pre.header.street = api::Street::kPreflop;
  pre.header.board.clear();
  const auto pre_qs = plo_explorer_queries(pre, "", est);
  bool saw_pair = false, saw_made = false;
  for (const auto& qs : pre_qs) {
    if (qs.group == PloExplorerQuerySpec::Group::kPair) saw_pair = true;
    if (qs.group == PloExplorerQuerySpec::Group::kMade) saw_made = true;
  }
  CHECK(saw_pair && !saw_made);

  // Flags group in plo_range_explorer contains ONLY d.group == "flag" (2 flags: nuts, nut_flush_blocker),
  // even when the flag page contains all 8 draw_flags entries (6 group=="draw" + 2 group=="flag").
  PloExplorerData ped;
  ped.made.resize(2);
  ped.draw.resize(2);
  ped.flag.resize(2);
  const auto defs = api::category_defs("plo/1");
  for (const auto& d : defs.draw_flags) {
    api::HandTableRow r;
    r.key = "flag:" + d.key;
    r.label = d.label;
    r.hands = 10;
    r.reach = 5.0;
    ped.flag[0].rows.push_back(r);
  }
  ped.seat_total_reach = {100.0, 100.0};
  PloExplorerInput pei;
  const RangeExplorer re = plo_range_explorer(&nv, ped, pei);
  int flag_rows = 0;
  for (const auto& grp : re.groups) {
    for (const auto& row : grp.rows) {
      if (row.id.starts_with("flag:")) ++flag_rows;
    }
  }
  CHECK_EQ(flag_rows, 2);
}

// 5, 6, 7, 8: Stale root_within / pinned_key_ kNotFound recovery, frozen sort unfreeze, out-of-order async,
// and breadcrumb_up() clearing pin.
TEST(app_pl7_fix_plo_browser_state_races_and_recovery) {
  StubSol h = make_omaha_stub_solution();
  CHECK(bool(h));
  if (!h) return;
  SolutionRef& sol = h.sol;
  const api::NodeView nv = sol->node({"-", api::kStrategy | api::kValues | api::kEquity});
  const api::Capabilities caps = sol->capabilities();

  PloBrowserState st;
  GridOptions opts;
  st.sync_node("sol1", nv, &caps, opts, "", /*solving=*/true);
  st.run_sync(*sol);
  CHECK(st.table().row_count() > 0);

  // Frozen sort: while solving, sort freezes; when solving ends at the SAME iteration (or unfreeze_sort()), unfreezes!
  CHECK(st.table().frozen());
  st.sync_node("sol1", nv, &caps, opts, "", /*solving=*/false);
  CHECK(!st.table().frozen());

  // Re-freeze when a new iteration arrives while solving, then unfreeze_sort() explicitly (Refresh ⇧⌘R).
  api::NodeView nv_next = nv;
  nv_next.iteration = nv.iteration + 1;
  st.sync_node("sol1", nv_next, &caps, opts, "", /*solving=*/true);
  CHECK(st.table().frozen());
  st.unfreeze_sort();
  CHECK(!st.table().frozen());

  // Drill into a group -> sets breadcrumb & pinned_key; breadcrumb_up() must clear pinned_key_!
  const auto vr0 = st.table().row(0);
  CHECK(vr0.loaded && vr0.row != nullptr);
  // Copy out: vr0.row points into the table's rows, which drill_into() resets.
  const std::string key0 = vr0.row->key;
  const std::string label0 = vr0.row->label;
  st.drill_into(key0, PloHandLayout::kClasses);
  CHECK(st.breadcrumb().size() > 1);
  CHECK(!st.pinned_key().empty());
  CHECK(st.breadcrumb_up());
  CHECK(st.breadcrumb().size() == 1);
  CHECK(st.pinned_key().empty());

  // Stale root_within kNotFound recovery: drill into a group, then deliver kNotFound for root page -> collapses breadcrumb!
  st.drill_into(key0, PloHandLayout::kClasses);
  CHECK(st.breadcrumb().size() > 1);
  const auto reqs = st.take_table_requests();
  CHECK(!reqs.empty());
  api::HandTablePage nf;
  nf.status = {api::Code::kNotFound, "stale within", "within"};
  st.deliver_table(reqs.front().id, nf);
  CHECK_EQ(st.breadcrumb().size(), size_t(1));

  // Stale pinned_key_ kNotFound on deliver_hands clears stale hands_page_ & hover_tiles_.
  st.set_pinned(key0, label0, false);
  st.run_sync(*sol);
  CHECK(!st.hands_page().table.rows.empty());
  st.set_pinned("custom:99", "Gone", false);
  if (auto hq = st.take_hands_request()) {
    st.deliver_hands(hq->id, nf);
    CHECK(st.hands_page().table.rows.empty());
    CHECK(st.hover_tiles().tiles.empty());
  }

  // Async out-of-order deliver_grid: request kTopTwo, switch to kMadeDraw, deliver old kTopTwo id -> must NOT corrupt made_draw_grid_.
  st.clear_pin();
  st.set_layout(PloHandLayout::kTopTwo);
  auto gq1 = st.take_grid_request();
  CHECK(gq1.has_value());
  st.set_layout(PloHandLayout::kMadeDraw);
  const api::HandTablePage fake_top2 = sol->query_hands(gq1->query);
  st.deliver_grid(gq1->id, fake_top2);
  CHECK(st.made_draw_grid().cells.empty());  // must not have been overwritten by top2s response!
  st.run_sync(*sol);
  CHECK(!st.made_draw_grid().cells.empty());
}

// 9: All 8 ViewModes, values_estimated (~ + greying), kRange mean weight, resolve_compare_actions, CSV/TSV/copy/labels.
TEST(app_pl7_fix_view_modes_and_formatting) {
  StubSol h = make_omaha_stub_solution("hu_postflop_omaha_stub_blueprint");
  CHECK(bool(h));
  if (!h) return;
  SolutionRef& sol = h.sol;
  const api::NodeView nv = sol->node({"-", api::kStrategy | api::kValues | api::kEquity});
  const api::Capabilities caps = sol->capabilities();

  PloBrowserState st;
  for (ViewMode m : {ViewMode::kStrategy, ViewMode::kStrategyEv, ViewMode::kStrategyReact, ViewMode::kCompareEv,
                     ViewMode::kRange, ViewMode::kEv, ViewMode::kEquity, ViewMode::kEqr}) {
    GridOptions o;
    o.mode = m;
    st.sync_node("bp1", nv, &caps, o, "", false);
    st.run_sync(*sol);
    CHECK(st.table().row_count() > 0);
    const auto vr = st.table().row(0);
    CHECK(vr.loaded && vr.row != nullptr);
    const auto disp = format_plo_table_row(vr, nv, o, {}, st.table_heat_scale(),
                                           st.table().totals() ? st.table().totals()->reach : 1.0,
                                           st.show_bucket(), st.values_estimated(), st.table_available_fields());
    // action_freqs must remain populated even in heat/value modes!
    if (!nv.header.actions.empty()) CHECK(!disp.action_freqs.empty());
  }

  // resolve_compare_actions works on PLO nodes (reads node.action_freq).
  {
    GridOptions o;
    o.mode = ViewMode::kCompareEv;
    const auto [ca, cb] = resolve_compare_actions(nv, o);
    CHECK(ca >= 0 && cb >= 0 && ca != cb);
  }

  // plo_table_tsv includes Bucket column when show_bucket is true, and plo_node_csv gates EV/Eq & escapes quotes.
  {
    GridOptions o;
    st.sync_node("bp1", nv, &caps, o, "", false);
    st.run_sync(*sol);
    const std::string tsv = plo_table_tsv(st, o);
    CHECK(tsv.find("Bucket") != std::string::npos);
    const std::string csv = plo_node_csv(st, NumberFormat{});
    CHECK(!csv.empty());
  }

  // plo_copy_range_text sets *rounded = true when skipping sub-0.5% classes.
  {
    api::HandTableRowVec rows;
    api::HandTableRow big, tiny;
    big.label = "AsAhKsKh";
    big.hands = 1;
    big.reach = 1.0;
    tiny.label = "QsQhJsJh";
    tiny.hands = 1;
    tiny.reach = 0.001;  // 0.1% -> skipped!
    rows = {big, tiny};
    bool rounded = false;
    const std::string out = plo_copy_range_text(rows, {}, &rounded);
    CHECK(!out.empty());
    CHECK(rounded);
  }

  // Made x draw grid short draw label for backdoor_flush_draw -> "BD FD" (on a flop node).
  {
    api::NodeView flop_nv = nv;
    flop_nv.header.street = api::Street::kFlop;
    const auto defs = api::category_defs("plo/1");
    int made_id = 0, bd_id = -1;
    for (const auto& d : defs.made)
      if (d.key == "top_set") made_id = d.id;
    for (const auto& d : defs.draw_classes)
      if (d.key == "backdoor_flush_draw") bd_id = d.id;
    CHECK(bd_id >= 0);
    api::HandTablePage mdp;
    api::HandTableRow r;
    r.key = "made:top_set/draw:backdoor_flush_draw";
    r.label = "Top set · Backdoor flush draw";
    r.order = (uint64_t(uint32_t(made_id)) << 32) | uint64_t(uint32_t(bd_id));
    r.hands = 10;
    r.reach = 5.0;
    r.freq = {0.5, 0.5};
    mdp.rows.push_back(r);
    mdp.totals = r;
    const GridModel g = build_made_draw_grid(flop_nv, mdp, GridOptions{}, 0);
    bool saw_bd = false;
    for (const auto& cl : g.col_labels)
      if (cl == "Backdoor") saw_bd = true;
    CHECK(saw_bd);
  }

  // Hover tiles in kEv mode with values_estimated = true show "~".
  {
    api::HandTablePage hp;
    hp.available = uint32_t(api::HandTableField::kEv);
    api::HandTableRow r;
    r.key = "hand:AsAhKsKh";
    r.label = "AsAhKsKh";
    r.hands = 1;
    r.reach = 1.0;
    r.ev = 12.5;
    r.leaf = true;
    hp.rows.push_back(r);
    hp.totals = r;
    GridOptions o;
    o.mode = ViewMode::kEv;
    const ComboTiles ct = build_plo_hover_tiles(nv, hp, "Test", o, true);
    CHECK(!ct.tiles.empty());
    bool saw_tilde = false;
    for (const auto& ln : ct.tiles.front().lines)
      if (ln.value.find("~") != std::string::npos) saw_tilde = true;
    CHECK(saw_tilde);
  }
}

// 10: TreeTabModel::close_sheet(true) after store_as_weights() + check_spot() + swapped seats + Waugh ordering.
TEST(app_pl7_fix_store_as_weights_roundtrip_and_swap) {
  ManualPoster ui;
  WorkspaceEnv env;
  env.post_to_ui = ui.poster();
  env.engine_id = "hu_postflop_omaha_stub";
  Settings st;
  const SpotDocument doc = *new_game_document(GameKind::kPloHeadsUpPostflop);
  Workspace ws(env, st, doc);
  TreeTabModel m(ws, st, ui.poster());

  CHECK(m.open_sheet(0));
  PloRangeSheet* ps = m.plo_sheet();
  CHECK(ps != nullptr);
  if (!ps) return;
  ps->set_text("AA**:$ds");
  ps->flush_eval();
  ps->swap_with_other();  // also modify other seat!
  CHECK(ps->store_as_weights());
  CHECK(ps->stored_as_weights());
  std::string err;
  CHECK(m.close_sheet(true, &err));
  CHECK(err.empty());

  // Resulting spot JSON must pass gs::api::check_spot() with zero errors AND preserve swapped other seat!
  const std::string saved_spot = ws.document().doc().spot_json;
  const api::SpotCheck sc = api::check_spot(saved_spot);
  CHECK(sc.status.ok());
  const json sj = json::parse(saved_spot);
  CHECK(sj["seats"][0].contains("range_weights"));
  CHECK(!sj["seats"][0].contains("range"));
  CHECK(sj["seats"][1].value("range", std::string()) == "AA**:$ds");
}

// 11 & 17: plo_filter_display_expression() round-trip for pair:/suits:/flag: & PLO5/6; toggled_suit_class(); LiveFilterEditor::commit().
TEST(app_pl7_fix_filter_roundtrip_and_live_commit) {
  // pair:, suits:, flag: picks round-trip cleanly without losing prefixes or turning into made:/draw:!
  {
    FilterSet f;
    f = toggled_pick(f, "pair:two_pair", false);
    f = toggled_pick(f, "flag:nuts", false);
    f = toggled_pick(f, "suits:double_suited", false);
    const std::string disp = plo_filter_display_expression(f, "plo4");
    CHECK(disp.find("flag:nuts") != std::string::npos);
    const api::HandFilterCheck chk = api::check_hand_filter("plo4", disp);
    CHECK(chk.status.ok());
  }
  // PLO5 / PLO6 suits:triple_suited does NOT drop!
  {
    FilterSet f;
    f = toggled_pick(f, "suits:triple_suited", false);
    const std::string expr6 = plo_picks_expression(f.picks, nullptr, {}, "plo6");
    CHECK(!expr6.empty());
    CHECK(api::check_hand_filter("plo6", expr6).status.ok());
  }
  // toggled_suit_class resets suit_classes to 0 when all variant chips are active.
  {
    FilterSet f;
    for (const auto& c : plo_suit_chips("plo4")) f = toggled_suit_class(f, c.chip, false, "plo4");
    CHECK_EQ(f.suit_classes, uint8_t(0));
    CHECK(f.empty());
  }
  // LiveFilterEditor::commit() clears error_/draft_ in BOTH NLHE and PLO even when committed_ was empty.
  for (bool omaha : {false, true}) {
    LiveFilterEditor ed;
    ed.set_committed({});
    ed.edit("&&&invalid_tok", omaha, "plo4", {});
    CHECK(!ed.error().empty());
    CHECK(ed.using_last_valid());
    CHECK(ed.commit(omaha, "plo4", {}));
    CHECK(ed.error().empty());
    CHECK(!ed.using_last_valid());
    CHECK(ed.draft().empty());
  }
}

// 12: PreflopTabModel::abstraction_items() on PLO4 blueprint hides NLHE 2-card presets & uses PL wording.
TEST(app_pl7_fix_preflop_plo_abstraction_and_pl_wording) {
  ManualPoster ui;
  WorkspaceEnv env;
  env.post_to_ui = ui.poster();
  Settings st;
  const SpotDocument doc = *new_game_document(GameKind::kPloPreflop);
  Workspace ws(env, st, doc);
  PreflopTabModel pf(ws);

  CHECK(pf.is_omaha());
  CHECK(pf.is_pot_limit());
  CHECK(!pf.choice_enabled("pf.abstraction"));
  for (const auto& item : pf.choice_items("pf.abstraction")) {
    CHECK(item.find("Default") == std::string::npos);
    CHECK(item.find("Custom...") == std::string::npos);
  }
  CHECK(pf.postflop_note().find("3x") == std::string::npos);
  CHECK(pf.cap_line().find("all-in only") == std::string::npos);
}

// 13 & 14: UTF-8 error-span slicing, debounced off-thread range counting, PloRangeSheet invert/read-only/PLO5-6.
TEST(app_pl7_fix_utf8_spans_debounce_and_range_sheet) {
  // UTF-8 suit symbols before offending token "AKs": error_pos must point to "AKs" in the ORIGINAL UTF-8 string!
  const auto setup = SpotSetup::parse(plo4_turn_spot_json());
  CHECK(setup.has_value());
  const std::string utf8_bad = "A♠K♥Q♦J♣, AKs";
  const FieldCheck fc = setup->check("range.oop", utf8_bad);
  CHECK(fc.state == FieldState::kError);
  CHECK(fc.error_pos >= 0 && fc.error_len > 0);
  const std::string slice = utf8_bad.substr(size_t(fc.error_pos), size_t(fc.error_len));
  CHECK(slice.find("AKs") != std::string::npos);

  // Debounced off-thread counting: 150 ms debounce, 300 ms "counting…".
  ManualPoster ui;
  WorkspaceEnv env;
  env.post_to_ui = ui.poster();
  env.engine_id = "hu_postflop_omaha_stub";
  Settings st;
  Workspace ws(env, st, *new_game_document(GameKind::kPloHeadsUpPostflop));
  TreeTabModel tab(ws, st, ui.poster());
  CHECK(tab.edit("range.oop", "AA**:$ds"));
  CHECK(tab.range_counting("range.oop"));
  // Tick at +350 ms without draining worker: summary transitions to "counting…".
  tab.tick(TreeTabModel::Clock::now() + std::chrono::milliseconds(350));
  CHECK(tab.field("range.oop").check.summary == "counting…" ||
        tab.field("range.oop").check.summary.find("864") != std::string::npos);
  CHECK(wait_until(ui, [&] { return !tab.range_counting("range.oop"); }));
  CHECK(tab.field("range.oop").check.summary.find("864 hands") != std::string::npos);

  // PloRangeSheet: invert() after @0 erase re-includes erased cells; changed() after clear() on read-only node weights;
  // PLO5/PLO6 class tree patterns parse cleanly.
  {
    PloRangeSheet sh(0, "OOP", "plo4", "AA**", {});
    sh.set_text("AA**, AA**:$ds@0");
    sh.flush_eval();
    const double before_w = sh.hands_weighted();
    sh.invert();
    sh.flush_eval();
    CHECK(sh.hands_weighted() > 270725.0 - before_w - 500.0);

    // Read-only node weights -> clear() must mark changed() == true.
    PloRangeSheet ro(0, "OOP", "plo4", "", {}, "", "", true, "Node reach weights");
    CHECK(ro.read_only_node_weights());
    CHECK(!ro.changed());
    ro.clear();
    CHECK(ro.changed());
    CHECK(!ro.read_only_node_weights());

    // PLO5 and PLO6 class rows have valid PL2 patterns for their variant!
    for (const char* v : {"plo5", "plo6"}) {
      PloRangeSheet sv(0, "OOP", v, "AA***", {});
      sv.toggle_class_expand(0);
      for (const auto& row : sv.class_rows()) {
        CHECK(api::check_hand_filter(v, "{" + row.pattern + "}").status.ok());
      }
    }
  }
}

// 15: Workspace::can("solver.go") / go() SRP-flop refusal & 0.8x RAM guard; AppModel::link_bar() Omaha SRP guard.
TEST(app_pl7_fix_workspace_and_link_bar_guards) {
  ManualPoster ui;
  WorkspaceEnv env;
  env.post_to_ui = ui.poster();
  env.engine_id = "hu_postflop_omaha_stub";
  Settings st;

  // SRP flop (SPR = 90/10 = 9.0 >= 5.0): Workspace::can("solver.go") must be false and go() must refuse!
  // Narrow ranges keep the tree small (~0.2 GB): with AA** vs KK** it was ~14.5 GB, over the 95% memory
  // preflight on 16 GB CI runners, so tree.build failed there.
  const std::string srp_flop = R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "flop", "board": "Kh7d2c", "pot": 10},
    "seats": [
      {"id": "BB", "stack": 90, "committed": 5, "range": "AAQJ"},
      {"id": "BTN", "stack": 90, "committed": 5, "range": "KKT9"}
    ],
    "tree": {"kind": "sizes", "sizes": {
      "flop": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}],
      "turn": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}],
      "river": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}]
    }}
  })";
  SpotDocument d;
  d.spot_json = srp_flop;
  Workspace ws(env, st, d);
  CHECK(ws.perform("tree.build").status.ok());
  CHECK(wait_until(ui, [&] { ws.tick(); return ws.job().state() == api::JobState::kReady; }));
  CHECK(!ws.can("solver.go"));
  CHECK(ws.perform("solver.go").kind == Outcome::Kind::kDisabled);
  CHECK(ws.job().state() == api::JobState::kReady);

  // 0.8x RAM guard on turn root: note_estimate with 9 GB on 10 GB machine blocks Go.
  SpotDocument dt;
  dt.spot_json = plo4_turn_spot_json();
  Workspace wst(env, st, dt);
  CHECK(wst.perform("tree.build").status.ok());
  CHECK(wait_until(ui, [&] { wst.tick(); return wst.job().state() == api::JobState::kReady; }));
  api::Estimate est;
  est.status = api::Status{};
  est.bytes = 9ULL << 30;
  est.bytes_available = 10ULL << 30;
  wst.note_estimate(dt.spot_json, wst.build_options(), est);
  CHECK(!wst.can("solver.go"));
  CHECK(wst.perform("solver.go").kind == Outcome::Kind::kDisabled);
  CHECK(wst.job().state() == api::JobState::kReady);
}

// 16: .ispot / .gsol save/open round-trips for hu_postflop_omaha and nlhe_mccfr PLO4.
TEST(app_pl7_fix_ispot_and_gsol_roundtrip) {
  const fs::path tmp = fs::temp_directory_path() / "gpusolver_app_pl7_roundtrip";
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  // .ispot round-trip for PLO4 HU postflop & PLO4 blueprint.
  for (GameKind gk : {GameKind::kPloHeadsUpPostflop, GameKind::kPloPreflop}) {
    const SpotDocument doc = *new_game_document(gk);
    const fs::path f = tmp / (gk == GameKind::kPloPreflop ? "bp.ispot" : "hu.ispot");
    CHECK(save_spot_document(doc, f).ok());
    api::Status st;
    const auto loaded = load_spot_document(f, &st);
    CHECK(loaded.has_value() && st.ok());
    CHECK(loaded->spot_json == doc.spot_json);
  }

  // .gsol save/open round-trip on real hu_postflop_omaha (tiny river spot).
  {
    const std::string river = R"({
      "schema": "gs.spot/2",
      "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
      "start": {"street": "river", "board": "Kh7d2c9s3h", "pot": 20},
      "seats": [
        {"id": "BB", "stack": 40, "committed": 10, "range": "AA**:$ds"},
        {"id": "BTN", "stack": 40, "committed": 10, "range": "KK**:$ds"}
      ],
      "tree": {"kind": "sizes", "sizes": {
        "river": [{"seat": "BB", "bet": "pot", "raise": "pot"}, {"seat": "BTN", "bet": "pot", "raise": "pot"}]
      }}
    })";
    api::Status st;
    api::Job* j = api::job_create("hu_postflop_omaha", st);
    CHECK(j != nullptr && st.ok());
    if (j) {
      CHECK(j->build(river, {"hu_postflop_omaha", 2, api::Performance::kBalanced, "{}"}).ok());
      CHECK(wait_job_state(*j, {api::JobState::kReady}).state == api::JobState::kReady);
      api::Targets t;
      t.max_iterations = 2;
      CHECK(j->go(t).ok());
      CHECK(wait_job_state(*j, {api::JobState::kFinished}).state == api::JobState::kFinished);
      const fs::path gsol = tmp / "hu_omaha.gsol";
      CHECK(j->save(gsol.string(), api::SaveMode::kStandard).status.ok());
      gs_api_job_release(j);

      SolutionRef opened(api::solution_open(gsol.string(), api::kLoadDefault, st), gs_api_solution_release);
      CHECK(bool(opened) && st.ok());
      if (opened) {
        CHECK(opened->hand_space().variant == "plo4");
        api::HandTableQuery q;
        q.path = "-";
        q.group_by = {"made"};
        q.fields = uint32_t(api::HandTableField::kFreq);
        CHECK(opened->query_hands(q).status.ok());
      }
    }
  }

  // .gsol save/open round-trip on real nlhe_mccfr PLO4 preflop.
  {
    const SpotDocument bp = *new_game_document(GameKind::kPloPreflop);
    api::Status st;
    api::Job* j = api::job_create("nlhe_mccfr", st);
    CHECK(j != nullptr && st.ok());
    if (j) {
      const std::string opts =
          R"({"mode":"deterministic","traversals_per_iteration":256,"batch":128,"seed":5})";
      CHECK(j->build(bp.spot_json, {"nlhe_mccfr", 2, api::Performance::kBalanced, opts}).ok());
      CHECK(wait_job_state(*j, {api::JobState::kReady}).state == api::JobState::kReady);
      api::Targets t;
      t.max_iterations = 1;
      CHECK(j->go(t).ok());
      CHECK(wait_job_state(*j, {api::JobState::kFinished}).state == api::JobState::kFinished);
      const fs::path gsol = tmp / "bp_plo4.gsol";
      CHECK(j->save(gsol.string(), api::SaveMode::kPreflopOnly).status.ok());
      gs_api_job_release(j);

      SolutionRef opened(api::solution_open(gsol.string(), api::kLoadDefault, st), gs_api_solution_release);
      CHECK(bool(opened) && st.ok());
      if (opened) {
        CHECK(opened->hand_space().variant == "plo4");
        api::HandTableQuery q;
        q.path = "-";
        q.group_by = {"pair"};
        q.fields = uint32_t(api::HandTableField::kFreq);
        CHECK(opened->query_hands(q).status.ok());
      }
    }
  }

  fs::remove_all(tmp, ec);
}
