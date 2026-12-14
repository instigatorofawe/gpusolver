// PL7b (docs/design/plo_ui.md §4, §7.4, §8, §10.2): Browser PLO Hand Views tests.
// * Omaha hand-space detection (capability / HandSpace driven, never engine id), game_label, hand_noun,
//   dock_tabs, NodeValues badge, capability-based Node Locking / Runouts disable reasons.
// * Classes tab: default chains (preflop, flop/turn, river, blueprint), expand / collapse / parent_row,
//   breadcrumb & `within` drill-down, frozen sort while solving, totals & row display formatting.
// * Top two 13x13 grid feed: 169 cells, diagonal light_backdrop, cell reach sum == seat_combos invariant,
//   suited/unsuited labels & tips, drill-down into Classes.
// * Made x draw grid feed: category_defs("plo/1") axis ordering (made strongest-at-top, draw weakest-to-strongest),
//   empty rows/cols dropped, empty pairs hatched (kBlocked), river single column "No draws on the river".
// * Hands tab (paged 200, no 4x4 matrix, Bucket column on blueprint) & hover tiles (K=4 cards parsed).
// * Real hu_postflop_omaha exact solve + real nlhe_mccfr PLO4 preflop & blueprint postflop browsing.
// * NLHE unchanged invariant.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "app/browser_model.hpp"
#include "app/game_chooser.hpp"
#include "app/plo_browser.hpp"
#include "app/settings.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
using nlohmann::json;

namespace {

struct RefHolder {
  api::Job* p = nullptr;
  explicit RefHolder(api::Job* x = nullptr) : p(x) {}
  ~RefHolder() {
    if (p) gs_api_job_release(p);
  }
  RefHolder(const RefHolder&) = delete;
  RefHolder& operator=(const RefHolder&) = delete;
};

api::Progress wait_job(api::Job& job, std::initializer_list<api::JobState> want, double timeout_s = 60.0) {
  const auto t0 = std::chrono::steady_clock::now();
  api::Progress pr;
  for (;;) {
    pr = job.progress(0);
    for (const auto w : want)
      if (pr.state == w) return pr;
    if (pr.state == api::JobState::kFailed) return pr;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) return pr;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

void pump_browser(ManualPoster& ui, BrowserModel& bm, double timeout_s = 10.0) {
  const auto t0 = std::chrono::steady_clock::now();
  while (bm.loading() && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < timeout_s) {
    ui.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ui.drain();
}

}  // namespace

TEST(app_pl7_views_labels_and_gates) {
  // Hand-space detection (never engine id).
  CHECK_EQ(hand_cards_for_variant("nlhe"), 2);
  CHECK_EQ(hand_cards_for_variant("plo4"), 4);
  CHECK_EQ(hand_cards_for_variant("plo5"), 5);
  CHECK_EQ(hand_cards_for_variant("plo6"), 6);

  const auto plo_hu = new_game_document(GameKind::kPloHeadsUpPostflop);
  CHECK(plo_hu.has_value());
  const api::HandSpace plo_hs = hand_space_for_spot(plo_hu->spot_json);
  CHECK(plo_hs.variant == "plo4" && plo_hs.cards == 4 && plo_hs.count == 270725u && plo_hs.order == "colex");
  CHECK(is_omaha_hand_space(plo_hs));
  CHECK(is_omaha_node(plo_hs));

  const api::HandSpace nlhe_hs = hand_space_for_spot(default_spot_document().spot_json);
  CHECK(nlhe_hs.variant == "nlhe" && nlhe_hs.cards == 2 && nlhe_hs.count == 1326u && nlhe_hs.order == "combo");
  CHECK(!is_omaha_hand_space(nlhe_hs));
  CHECK(!is_omaha_node(nlhe_hs));

  // game_label & hand_noun.
  CHECK(game_label_for("nlhe", "nl").empty());
  CHECK(game_label_for("plo4", "pl") == "PLO4 · pot-limit");
  CHECK(game_label_for("plo4", "nl") == "PLO4 · no-limit");
  CHECK(game_label_for("plo5", "pl") == "PLO5 · pot-limit");
  CHECK(game_label_for("plo6", "pl") == "PLO6 · pot-limit");
  CHECK(game_label_for_spot(plo_hu->spot_json) == "PLO4 · pot-limit");
  CHECK(game_label_for_spot(default_spot_document().spot_json).empty());

  CHECK(hand_noun(true, true, true) == "Hands");
  CHECK(hand_noun(true, true, false) == "hands");
  CHECK(hand_noun(true, false, true) == "Hand");
  CHECK(hand_noun(false, true, true) == "Combos");
  CHECK(hand_noun(false, true, false) == "combos");

  // Dock tabs follow game family.
  const auto nlhe_tabs = dock_tabs(false);
  const auto plo_tabs = dock_tabs(true);
  CHECK_EQ(nlhe_tabs.size(), size_t(2));
  CHECK(nlhe_tabs[1].title == "Combos");
  CHECK_EQ(plo_tabs.size(), size_t(2));
  CHECK(plo_tabs[1].title == "Hands");

  // Blueprint Bucket column gate & Node Locking / Runouts disabled reasons.
  api::Capabilities caps;
  caps.card_abstraction = false;
  caps.node_locking = false;
  caps.runouts = false;
  api::NodeView nv;
  nv.flags.abstracted = false;
  CHECK(!show_bucket_column(&caps, nv));
  CHECK(plo_node_lock_disabled_reason(&caps, nv) == "This engine does not support node locks.");
  CHECK(plo_runouts_disabled_reason(&caps, nv) == "This engine does not support runouts.");

  caps.card_abstraction = true;
  CHECK(!show_bucket_column(&caps, nv));  // preflop node not abstracted
  nv.flags.abstracted = true;
  CHECK(show_bucket_column(&caps, nv));
  CHECK(plo_node_lock_disabled_reason(&caps, nv).find("card-bucket") != std::string::npos);

  // Breadcrumb & within segment formatting.
  const auto c0 = build_breadcrumb("");
  CHECK_EQ(c0.size(), size_t(1));
  CHECK(c0[0].within.empty() && c0[0].label == "All");

  const auto c1 = build_breadcrumb("top2s:AKs");
  CHECK_EQ(c1.size(), size_t(2));
  CHECK(c1[1].within == "top2s:AKs" && c1[1].label == "AK, top card suited");

  const auto c2 = build_breadcrumb("made:top_set/draw:nut_flush_draw");
  CHECK_EQ(c2.size(), size_t(3));
  CHECK(c2[1].label == "Top set");
  CHECK(c2[2].label == "Nut flush draw");
  CHECK(parent_within("made:top_set/draw:nut_flush_draw") == "made:top_set");
  CHECK(parent_within("top2s:AKs").empty());

  // Card parsing for K=4 hands.
  const auto cards = parse_hand_cards("AsKhQdJc");
  CHECK_EQ(cards.size(), size_t(4));
  const auto cards_mult = parse_hand_cards("AsKhQdJc ×2");
  CHECK_EQ(cards_mult.size(), size_t(4));
  CHECK(cards == cards_mult);
}

TEST(app_pl7_views_hu_postflop_omaha_river) {
  // Small real PLO4 river solve on hu_postflop_omaha.
  const std::string spot =
      R"({"schema":"gs.spot/2","game":{"variant":"plo4","limit":"pl","bb":2,"chip_unit":1},"start":{"street":"river",)"
      R"("board":"Th8h4s3c2h","pot":100},"seats":[{"id":"BB","stack":300,"range":"AA**,KK**,JT98"},)"
      R"({"id":"BTN","stack":300,"range":"AA**,QQ**,9876"}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
      R"("raise_cap":[1,1,1],"cap_mode":"max","sizes":{"river":[{"seat":"BB","bet":"50,pot","raise":"pot"},)"
      R"({"seat":"BTN","bet":"50,pot","raise":"pot"}]}}})";

  api::Status st;
  RefHolder job(api::job_create("hu_postflop_omaha", st));
  CHECK(job.p != nullptr && st.ok());
  if (!job.p) return;

  api::EngineOptions eo;
  eo.engine_id = "hu_postflop_omaha";
  eo.threads = 2;
  CHECK(job.p->build(spot, eo).ok());
  CHECK(wait_job(*job.p, {api::JobState::kReady}).state == api::JobState::kReady);
  api::Targets tg;
  tg.target_metric = 0;
  tg.max_iterations = 8;
  CHECK(job.p->go(tg).ok());
  CHECK(wait_job(*job.p, {api::JobState::kFinished}).state == api::JobState::kFinished);

  SolutionRef sol = adopt_solution(job.p->solution());
  CHECK(bool(sol));
  if (!sol) return;

  // BrowserModel detects Omaha via HandSpace + Capabilities, and builds range-level ActionChips!
  ManualPoster ui;
  BrowserModel bm(ui.poster());
  bm.set_source(sol, "-");
  pump_browser(ui, bm);

  CHECK(bm.is_omaha());
  CHECK(bm.supports_hand_tables());
  CHECK(bm.hand_space().cards == 4);
  CHECK(bm.game_label() == "PLO4 · pot-limit");
  CHECK(bm.snapshot() != nullptr);
  const auto& snap = *bm.snapshot();
  CHECK(snap.is_omaha);
  CHECK(!snap.show_bucket);
  CHECK(!snap.grid.actions.empty());  // ActionSummary boxes work on PLO!

  // NodeValues carries game_label and no abstracted badge on exact solve.
  const NodeValues nv = node_values(&snap.node(), bm.number_format(), 0, true, Platform::kMac, snap.nav->line,
                                    bm.game_label(), bm.is_omaha());
  CHECK(nv.game_label == "PLO4 · pot-limit");
  CHECK(nv.badge.empty());
  CHECK(nv.description.find("hands") != std::string::npos);

  // Workspace capability gates for PLO postflop.
  {
    WorkspaceEnv env;
    env.post_to_ui = ui.poster();
    Settings settings;
    SpotDocument doc;
    doc.spot_json = spot;
    Workspace ws(env, settings, doc);
    CHECK(ws.omaha());
    const auto nla = ws.node_lock_access(snap.node());
    CHECK(!nla.enabled && !nla.editable);
    CHECK(nla.reason == "This engine does not support node locks.");
    CHECK(!ws.supports_runouts());
    CHECK(!ws.runouts_disabled_reason().empty());
  }

  // PloBrowserState: Classes tab on river.
  const api::Capabilities caps = sol->capabilities();
  PloBrowserState state;
  state.sync_node("sol1", snap.node(), &caps, bm.grid_options(), "", false);
  CHECK(state.layout() == PloHandLayout::kClasses);
  CHECK(!state.show_bucket());
  // River default chain drops Draw level -> Made > Hand!
  CHECK(state.chain() == (std::vector<std::string>{"made", "iso_board"}));
  CHECK(state.run_sync(*sol) > 0);
  CHECK(state.table().row_count() > 0);
  CHECK(state.table().totals().has_value());
  CHECK(state.totals_text().find("hands at this node") != std::string::npos);

  // Sum of top-level row hands == totals.hands.
  const int top_rows = state.table().row_count();
  uint32_t sum_hands = 0;
  for (int i = 0; i < top_rows; ++i) {
    const auto vr = state.table().row(i);
    CHECK(vr.loaded && vr.row != nullptr && vr.depth == 0 && vr.expandable);
    sum_hands += vr.row->hands;
  }
  CHECK_EQ(sum_hands, state.table().totals()->hands);

  // Format top row for HandClassTable: mix bands sum to ~1, EV present, bucket empty.
  const PloTableRowDisplay disp = format_plo_table_row(
      state.table().row(0), snap.node(), bm.grid_options(), {}, state.table_heat_scale(),
      state.table().totals()->reach, state.show_bucket(), state.values_estimated(), state.table_available_fields());
  CHECK(disp.loaded && !disp.bands.empty() && !disp.range_pct.empty() && !disp.hands_text.empty());
  CHECK(disp.bucket_text.empty());

  // Expand & collapse row 0 + parent_row check.
  CHECK(state.expand(0));
  CHECK(state.run_sync(*sol) > 0);
  CHECK(state.table().row_count() > top_rows);
  CHECK(state.table().row(1).depth == 1);
  CHECK_EQ(state.table().parent_row(1), 0);
  CHECK(state.collapse(0));
  CHECK_EQ(state.table().row_count(), top_rows);

  // Frozen sort while solving: changing iteration stamp with solving=true preserves key order and emits kChanged.
  std::vector<std::string> before_keys;
  for (int i = 0; i < state.table().row_count(); ++i) before_keys.push_back(state.table().row(i).row->key);
  state.table().take_changes();
  api::NodeView next_it = snap.node();
  next_it.iteration += 5;
  next_it.values_iteration += 5;
  state.sync_node("sol1", next_it, &caps, bm.grid_options(), "", true /* solving */);
  CHECK(state.run_sync(*sol) > 0);
  std::vector<std::string> after_keys;
  for (int i = 0; i < state.table().row_count(); ++i) after_keys.push_back(state.table().row(i).row->key);
  CHECK(before_keys == after_keys);
  const auto changes = state.table().take_changes();
  CHECK(!changes.empty());
  for (const auto& c : changes) CHECK(c.kind == HandTableChange::Kind::kChanged);

  // Top two 13x13 grid feed & invariant.
  CHECK(state.set_layout(PloHandLayout::kTopTwo));
  CHECK(state.run_sync(*sol) > 0);
  const GridModel& top2 = state.top2s_grid();
  CHECK_EQ(top2.columns, 13);
  CHECK_EQ(top2.cells.size(), size_t(169));
  CHECK(top2.row_labels.empty() && top2.col_labels.empty());
  CHECK(top2.cells[0].label == "AA" && top2.cells[0].light_backdrop);
  CHECK(top2.cells[1].label == "AK" && !top2.cells[1].light_backdrop);
  CHECK(top2.cell_keys[1] == "top2s:AKs" && top2.cell_tips[1] == "AK, top card suited");
  CHECK(top2.cell_keys[13] == "top2s:AKo" && top2.cell_tips[13] == "AK, top card unsuited");
  double reach_sum = 0.0;
  for (const auto& cell : top2.cells)
    if (cell.state == CellState::kInRange) reach_sum += cell.combos;
  CHECK_NEAR(reach_sum, snap.node().seat_combos[size_t(state.seat())], 1e-2);

  // Drill-down from Top two AA cell into Classes -> breadcrumb + scoped totals!
  CHECK(top2.cells[0].state == CellState::kInRange);
  state.drill_into("top2s:AA", PloHandLayout::kTopTwo);
  CHECK(state.layout() == PloHandLayout::kClasses);
  CHECK(state.root_within() == "top2s:AA");
  CHECK_EQ(state.breadcrumb().size(), size_t(2));
  CHECK(state.breadcrumb()[1].label == "AA");
  CHECK(state.run_sync(*sol) > 0);
  CHECK(state.table().totals().has_value());
  CHECK_NEAR(state.table().totals()->reach, top2.cells[0].combos, 1e-2);

  // Hands tab & hover tiles populated for the pinned AA scope!
  const PloHandsPage& hp = state.hands_page();
  CHECK(hp.total_hands > 0 && !hp.table.rows.empty());
  CHECK(hp.table.rows.size() <= size_t(kPloHandsPageSize));
  for (const int m : hp.table.matrix) CHECK_EQ(m, -1);  // 4x4 NLHE suit matrix hidden
  const ComboTiles& tiles = state.hover_tiles();
  CHECK(!tiles.tiles.empty() && tiles.tiles.size() <= size_t(kPloLeafTilesLimit));
  for (const auto& t : tiles.tiles) CHECK_EQ(t.cards.size(), size_t(4));  // 4-card PLO tiles

  // Breadcrumb up returns to All.
  CHECK(state.breadcrumb_up());
  CHECK(state.root_within().empty());
  CHECK_EQ(state.breadcrumb().size(), size_t(1));

  // Made x draw grid on river: single column "No draws on the river", made categories strongest-at-top.
  CHECK(state.set_layout(PloHandLayout::kMadeDraw));
  CHECK(state.run_sync(*sol) > 0);
  const GridModel& md = state.made_draw_grid();
  CHECK_EQ(md.columns, 1);
  CHECK_EQ(md.col_labels.size(), size_t(1));
  CHECK(md.col_labels[0] == "No draws on the river");
  CHECK_EQ(md.row_labels.size(), md.cells.size());
  CHECK(!md.row_labels.empty());
  // Verify strongest-at-top ordering against category_defs("plo/1").
  const api::CategoryDefs defs = api::category_defs("plo/1");
  auto made_order_of = [&](const std::string& lbl) -> int {
    for (const auto& d : defs.made)
      if (d.label == lbl) return d.order;
    return -1;
  };
  for (size_t i = 1; i < md.row_labels.size(); ++i)
    CHECK(made_order_of(md.row_labels[i - 1]) > made_order_of(md.row_labels[i]));
}

TEST(app_pl7_views_plo_preflop_and_blueprint) {
  // PLO4 preflop + abstracted postflop blueprint on nlhe_mccfr.
  const std::string bp_spot =
      R"({"schema":"gs.spot/2","game":{"variant":"plo4","limit":"pl","chip_unit":1,"bb":100,"sb":50},)"
      R"("seats":[{"id":"BB","stack":10000},{"id":"SB","stack":10000}],)"
      R"("start":{"street":"preflop"},)"
      R"("tree":{"kind":"rules","max_postflop_players":2,)"
      R"("preflop":[{"allow":["fold","check","call","max"]}],)"
      R"("postflop":[{"when":{"players":2},"tree":{"kind":"sizes","syntax":"engine","raise_cap":[1,1,1],)"
      R"("sizes":{"flop":[{"role":"OOP","bet":"50%","raise":"pot"},{"role":"IP","bet":"50%","raise":"pot"}],)"
      R"("turn":[{"role":"OOP","bet":"50%","raise":"pot"},{"role":"IP","bet":"50%","raise":"pot"}],)"
      R"("river":[{"role":"OOP","bet":"50%","raise":"pot"},{"role":"IP","bet":"50%","raise":"pot"}]}}}]}})";

  api::Status st;
  RefHolder job(api::job_create("nlhe_mccfr", st));
  CHECK(job.p != nullptr && st.ok());
  if (!job.p) return;

  api::EngineOptions eo;
  eo.engine_id = "nlhe_mccfr";
  eo.threads = 2;
  eo.engine_json =
      R"({"mode":"deterministic","traversals_per_iteration":256,"batch":128,"seed":11,)"
      R"("abstraction":{"fingerprint":"synthetic:merged:4:16,32,32"}})";
  CHECK(job.p->build(bp_spot, eo).ok());
  CHECK(wait_job(*job.p, {api::JobState::kReady}).state == api::JobState::kReady);
  api::Targets tg;
  tg.target_metric = 0;
  tg.max_iterations = 1;
  CHECK(job.p->go(tg).ok());
  CHECK(wait_job(*job.p, {api::JobState::kFinished}).state == api::JobState::kFinished);

  SolutionRef sol = adopt_solution(job.p->solution());
  CHECK(bool(sol));
  if (!sol) return;
  const api::Capabilities caps = sol->capabilities();
  CHECK(caps.hand_tables && caps.card_abstraction);

  ManualPoster ui;
  BrowserModel bm(ui.poster());
  bm.set_source(sol, "-");
  pump_browser(ui, bm);
  CHECK(bm.is_omaha() && bm.game_label() == "PLO4 · pot-limit");
  CHECK(bm.snapshot() != nullptr);

  // 1. Preflop root node: default chain is Pairs > Suits > Top two > Class; Made x draw disabled; 169 top2s cells.
  {
    const auto& snap = *bm.snapshot();
    CHECK(!snap.show_bucket);
    CHECK(!plo_layout_available(PloHandLayout::kMadeDraw, snap.node()));

    PloBrowserState state;
    state.sync_node("bp", snap.node(), &caps, bm.grid_options(), "", false);
    CHECK(state.chain() == (std::vector<std::string>{"pair", "suits", "top2s", "iso"}));
    CHECK(!state.show_bucket());
    CHECK(state.run_sync(*sol) > 0);
    CHECK(state.table().totals().has_value());
    CHECK_EQ(state.table().totals()->hands, 270725u);

    CHECK(!state.set_layout(PloHandLayout::kMadeDraw));  // refused at preflop
    CHECK(state.set_layout(PloHandLayout::kTopTwo));
    CHECK(state.run_sync(*sol) > 0);
    const GridModel& t2 = state.top2s_grid();
    CHECK_EQ(t2.cells.size(), size_t(169));
    int in_range = 0;
    double reach_sum = 0.0;
    for (const auto& c : t2.cells) {
      if (c.state == CellState::kInRange) {
        ++in_range;
        reach_sum += c.combos;
      }
    }
    CHECK_EQ(in_range, 169);  // every cell of full PLO4 preflop range is non-empty
    CHECK_NEAR(reach_sum, snap.node().seat_combos[size_t(snap.node().header.actor)], 1e-2);
  }

  // 2. Blueprint postflop flop node (C/X/DAhKd2c): abstracted badge, Bucket column, Bucket > Hand preset,
  //    and multi-column Made x draw with draws & hatched empty pairs via real Solution::query_hands!
  {
    const std::string flop_path = "C/X/DAhKd2c";
    api::HandTableQuery probe_q;
    probe_q.path = flop_path;
    probe_q.group_by = {"bucket"};
    probe_q.fields = uint32_t(api::HandTableField::kFreq) | uint32_t(api::HandTableField::kBucket);
    const api::HandTablePage probe_p = sol->query_hands(probe_q);
    CHECK(probe_p.status.ok() && !probe_p.rows.empty());

    // Build a realistic abstracted flop NodeView matching the blueprint node (VariantBackend::navigate
    // does not browse blueprint postflop yet, while Solution::query_hands serves full flop hand tables).
    api::NodeView flop_nv;
    flop_nv.status = {};
    flop_nv.header.path = flop_path;
    flop_nv.header.kind = api::NodeKind::kDecision;
    flop_nv.header.street = api::Street::kFlop;
    flop_nv.header.actor = 0;
    flop_nv.header.pot = 200;
    flop_nv.header.board = {int32_t(*parse_card("Ah")), int32_t(*parse_card("Kd")), int32_t(*parse_card("2c"))};
    flop_nv.seats = {{0, "BB", "OOP"}, {1, "SB", "IP"}};
    for (const std::string& tok : probe_p.actions) {
      api::Action a;
      a.token = tok;
      a.label = tok == "X" ? "Check" : ("Bet " + tok.substr(1));
      a.kind = tok == "X" ? api::ActionKind::kCheck : api::ActionKind::kBet;
      a.seat = 0;
      flop_nv.header.actions.push_back(std::move(a));
    }
    flop_nv.flags.abstracted = true;
    flop_nv.values_estimated = true;

    CHECK(show_bucket_column(&caps, flop_nv));
    const NodeValues nv = node_values(&flop_nv, bm.number_format(), 0, true, Platform::kMac, {}, bm.game_label(), true);
    CHECK(nv.game_label == "PLO4 · pot-limit");
    CHECK(nv.badge == "≈ abstracted");

    PloBrowserState state;
    state.sync_node("bp", flop_nv, &caps, bm.grid_options(), "", false);
    CHECK(state.show_bucket());
    // Default postflop flop chain is Made > Draw > Hand, and presets include Bucket > Hand!
    CHECK(state.chain() == (std::vector<std::string>{"made", "draw", "iso_board"}));
    int bucket_preset = -1;
    for (size_t i = 0; i < state.presets().size(); ++i)
      if (state.presets()[i].id == "bp.bucket_hand") bucket_preset = int(i);
    CHECK(bucket_preset >= 0);

    // Switch to Bucket > Hand preset and verify Bucket column formatting.
    CHECK(state.set_chain_preset(bucket_preset));
    CHECK(state.run_sync(*sol) > 0);
    CHECK(state.table().row_count() > 0 && state.table().row_count() <= 16);
    const PloTableRowDisplay r0 = format_plo_table_row(
        state.table().row(0), flop_nv, bm.grid_options(), {}, state.table_heat_scale(),
        state.table().totals()->reach, state.show_bucket(), state.values_estimated(), state.table_available_fields());
    CHECK(r0.bucket_text.starts_with("≈ b"));

    // Pin bucket 0 -> Hands tab shows Bucket column and abstracted bucket note!
    state.set_pinned(state.table().row(0).row->key, state.table().row(0).row->label, false);
    CHECK(state.run_sync(*sol) > 0);
    const PloHandsPage& hp = state.hands_page();
    CHECK(hp.show_bucket);
    CHECK(hp.bucket_note == "Hands in a bucket share a strategy (≈)");
    CHECK(!hp.table.columns.empty() && hp.table.columns.back() == "Bucket");
    CHECK(!hp.table.rows.empty() && hp.table.rows[0].values.back().starts_with("≈ b"));

    // Made x draw on flop: multiple draw columns, ordered by category_defs("plo/1"), hatched empty pairs.
    CHECK(state.set_layout(PloHandLayout::kMadeDraw));
    CHECK(state.run_sync(*sol) > 0);
    const GridModel& md = state.made_draw_grid();
    CHECK(md.columns > 1 && md.columns <= 8);
    CHECK_EQ(md.col_labels.size(), size_t(md.columns));
    CHECK(!md.col_labels.empty() && md.col_labels.front() == "No draw");
    CHECK_EQ(md.cells.size(), md.row_labels.size() * md.col_labels.size());
    bool any_in_range = false, any_blocked = false;
    for (const auto& c : md.cells) {
      if (c.state == CellState::kInRange) any_in_range = true;
      if (c.state == CellState::kBlocked) any_blocked = true;
    }
    CHECK(any_in_range);
    CHECK(any_blocked);  // some (made, draw) pairs are impossible/empty and hatched
  }
}

TEST(app_pl7_views_nlhe_unchanged) {
  // NLHE spot remains untouched: not Omaha, empty game_label, no label strips on StrategyGrid, "Combos" noun.
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.force_engine_id = true;
  env.post_to_ui = ui.poster();
  Settings st;
  Workspace ws(env, st, default_spot_document());
  CHECK(!ws.omaha());
  CHECK(ws.perform("tree.build").ok());
  const auto t0 = std::chrono::steady_clock::now();
  while (ws.job().state() != api::JobState::kReady &&
         std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
    ws.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(ws.job().state() == api::JobState::kReady);
  pump_browser(ui, ws.browser());
  CHECK(!ws.browser().is_omaha());
  CHECK(ws.browser().game_label().empty());
  CHECK(ws.browser().snapshot() != nullptr);
  const auto& snap = *ws.browser().snapshot();
  CHECK(!snap.is_omaha && !snap.show_bucket);
  CHECK(snap.grid.row_labels.empty() && snap.grid.col_labels.empty());
  const NodeValues nv = node_values(&snap.node(), ws.browser().number_format(), 0, true, Platform::kMac,
                                    snap.nav->line, ws.browser().game_label(), ws.browser().is_omaha());
  CHECK(nv.game_label.empty() && nv.badge.empty());
  CHECK(nv.description.find("combos") != std::string::npos);
}
