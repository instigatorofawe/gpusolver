// U15: browser extras unit tests (EQR + stale EQR, Compare EV, Strategy+React, real frequency + U7-b7,
// cell fills + normalize, size grouping, Copy Node Table, NodeCache + prefetch, line memory, auto-refresh,
// lock re-query, Settings schema 6).
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include "app/browser_model.hpp"
#include "app/cards.hpp"
#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/job_model.hpp"
#include "app/node_cache.hpp"
#include "app/node_export.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "app/settings.hpp"
#include "app/size_group.hpp"
#include "app/strategy_react.hpp"
#include "app/view_state.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {

bool settle(BrowserModel& b, ManualPoster& ui, int max_ms = 2000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    ui.drain();
    if (!b.loading() && b.snapshot()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ui.drain();
  return !b.loading() && b.snapshot() != nullptr;
}

std::unique_ptr<JobModel> solved_stub(uint32_t iters = 10) {
  auto j = std::make_unique<JobModel>("hu_postflop_stub");
  const std::string spot = test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"));
  const auto doc = SpotDocument::parse(spot);
  api::EngineOptions eo;
  eo.engine_id = "hu_postflop_stub";
  j->build(doc->spot_json, eo);
  for (int i = 0; i < 200; ++i) {
    j->poll();
    if (j->state() == api::JobState::kReady) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (iters > 0) {
    api::Targets t;
    t.max_iterations = iters;
    t.target_metric = 0;
    j->go(t);
    for (int i = 0; i < 400; ++i) {
      j->poll();
      if (j->state() == api::JobState::kFinished || j->state() == api::JobState::kStopped) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  return j;
}

}  // namespace

TEST(app_u15_eqr_and_stale) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  o.mode = ViewMode::kEqr;
  const GridModel fresh = build_grid(nav.node, o);
  bool any_pct = false;
  for (const auto& c : fresh.cells) {
    if (c.state == CellState::kInRange && !c.corner.empty()) {
      CHECK(c.corner.find('%') != std::string::npos);
      any_pct = true;
    }
  }
  CHECK(any_pct);
  const std::string ro_fresh = value_readout(&nav.node, ViewMode::kEqr, 0, NumberFormat{});
  CHECK(ro_fresh.find("EQR:") != std::string::npos && ro_fresh.find('%') != std::string::npos);

  // Stale EQR (E2b §6 / gui_contracts.md §4.12): values_stale with empty eqr/seat_eqr must NOT synthesize EQR.
  api::NodeView stale = nav.node;
  stale.values_stale = true;
  stale.eqr.clear();
  stale.seat_eqr.clear();
  const GridModel gs_stale = build_grid(stale, o);
  bool any_dash = false;
  for (const auto& c : gs_stale.cells) {
    if (c.state == CellState::kInRange) {
      CHECK(c.corner == "–");
      any_dash = true;
    }
  }
  CHECK(any_dash);
  CHECK(value_readout(&stale, ViewMode::kEqr, 0, NumberFormat{}).find("Refresh") != std::string::npos);

  // Combo tiles show "–" for EQR when stale (pick an in-range class).
  int in_range_cls = -1;
  for (int k = 0; k < kNumClasses; ++k)
    if (fresh.cells[size_t(k)].state == CellState::kInRange) {
      in_range_cls = k;
      break;
    }
  CHECK(in_range_cls >= 0);
  ComboTileOptions to;
  to.mode = ViewMode::kEqr;
  const ComboTiles ct = combo_tiles(stale, 0, in_range_cls, to);
  bool saw_dash = false;
  for (const auto& t : ct.tiles)
    if (t.state == 0)
      for (const auto& l : t.lines)
        if (l.label == "EQR") {
          CHECK(l.value == "–");
          saw_dash = true;
        }
  CHECK(saw_dash);
}

TEST(app_u15_compare_ev) {
  const api::NavResult nav = test::load_nav("nav_root");
  CHECK(nav.node.header.actions.size() >= 2);
  GridOptions o;
  o.mode = ViewMode::kCompareEv;
  o.compare_a = 0;
  o.compare_b = 1;
  const GridModel g1 = build_grid(nav.node, o);
  CHECK_EQ(g1.compare_a, 0);
  CHECK_EQ(g1.compare_b, 1);
  CHECK(g1.title.find("Compare") != std::string::npos);
  CHECK(g1.bands.empty());  // value heat map

  const auto diff1 = class_compare_ev(nav.node, g1.seat, 0, 1);
  const auto diff2 = class_compare_ev(nav.node, g1.seat, 1, 0);
  bool any_val = false;
  for (int k = 0; k < kNumClasses; ++k) {
    if (diff1[size_t(k)]) {
      any_val = true;
      CHECK(diff2[size_t(k)].has_value());
      CHECK_NEAR(*diff1[size_t(k)], -*diff2[size_t(k)], 1e-9);
      CHECK(!g1.cells[size_t(k)].corner.empty());
    }
  }
  CHECK(any_val);

  // Heat scale is diverging centred at 0.
  const HeatScale sc = value_scale(nav.node, o);
  CHECK(sc.kind == HeatScale::Kind::kDiverging);
  CHECK_NEAR(sc.centre, 0.0, 1e-12);
  CHECK_NEAR(sc.lower, -sc.upper, 1e-12);

  // Combo tiles include ΔEV and both action EVs (pick an in-range class).
  int in_range_cls = -1;
  for (int k = 0; k < kNumClasses; ++k)
    if (g1.cells[size_t(k)].state == CellState::kInRange) {
      in_range_cls = k;
      break;
    }
  CHECK(in_range_cls >= 0);
  ComboTileOptions to;
  to.mode = ViewMode::kCompareEv;
  to.compare_a = 0;
  to.compare_b = 1;
  to.scale = sc;
  const ComboTiles ct = combo_tiles(nav.node, g1.seat, in_range_cls, to);
  bool has_delta = false;
  for (const auto& t : ct.tiles)
    if (t.state == 0)
      for (const auto& l : t.lines)
        if (l.label == "ΔEV") has_delta = true;
  CHECK(has_delta);
}

TEST(app_u15_strategy_react) {
  // Build a synthetic parent node + opponent child node and verify O(1326) card-removal math against O(1326^2).
  api::NodeView parent = test::load_nav("nav_root").node;
  const int actor = parent.header.actor;
  const int opp = 1 - actor;
  const size_t na = parent.header.actions.size();
  CHECK(na >= 2);

  auto child0 = std::make_shared<api::NodeView>(parent);
  child0->header.actor = opp;
  auto mk_act = [](api::ActionKind kind, int64_t street_to, double pf, const char* tok, const char* lbl) {
    api::Action a;
    a.kind = kind;
    a.street_to = street_to;
    a.total_commit = street_to;
    a.pot_fraction = pf;
    a.token = tok;
    a.label = lbl;
    return a;
  };
  child0->header.actions = {
      mk_act(api::ActionKind::kFold, 0, 0.0, "F", "Fold"),
      mk_act(api::ActionKind::kCall, 18, 0.0, "C", "Call"),
  };
  child0->strategy.assign(2 * size_t(kNumCombos), 0.0f);
  for (int c = 0; c < kNumCombos; ++c) {
    const float p_call = (c % 3 == 0) ? 0.8f : 0.2f;
    child0->strategy[0 * size_t(kNumCombos) + size_t(c)] = 1.0f - p_call;
    child0->strategy[1 * size_t(kNumCombos) + size_t(c)] = p_call;
  }

  std::vector<std::shared_ptr<const api::NodeView>> children(na, nullptr);
  children[0] = child0;
  const ReactData rd =
      compute_strategy_react(parent, children, ActionPalette{}, BandOrder::kAggressiveFirst, NumberFormat{});
  CHECK(!rd.empty());
  CHECK(rd.branches[0].has_react);
  CHECK(!rd.branches[1].has_react);
  CHECK_EQ(rd.branches[0].reactions.size(), size_t(2));
  CHECK(!rd.branches[0].summary.empty());

  // Verify card-removal-weighted probabilities against direct O(1326^2) summation for 40 sample combos.
  const float* opp_reach = hand_row(child0->reach, opp);
  const CardMask board = board_mask(child0->header.board);
  for (int c = 0; c < kNumCombos; c += 31) {
    if (combo_mask(c) & board) continue;
    double tot = 0, call_num = 0;
    for (int o = 0; o < kNumCombos; ++o) {
      if ((combo_mask(o) & board) || (combo_mask(o) & combo_mask(c))) continue;
      const double w = opp_reach[o];
      if (w <= 0) continue;
      tot += w;
      call_num += w * double(child0->strategy[1 * size_t(kNumCombos) + size_t(o)]);
    }
    if (tot > 0) {
      // Aggressive-first order puts Call before Fold -> reaction index 0 is Call.
      CHECK_NEAR(double(rd.branches[0].combo_prob[0][size_t(c)]), call_num / tot, 1e-4);
      CHECK_NEAR(double(rd.branches[0].combo_prob[0][size_t(c)] + rd.branches[0].combo_prob[1][size_t(c)]), 1.0, 1e-4);
    }
  }

  // build_grid in kStrategyReact emits vertical sub-bands (y0..y1) inside action 0's horizontal stripe.
  GridOptions go;
  go.mode = ViewMode::kStrategyReact;
  go.react = std::make_shared<ReactData>(rd);
  const GridModel gm = build_grid(parent, go);
  bool saw_vertical_split = false;
  for (const auto& b : gm.bands)
    if (b.y0 > 0.0f || b.y1 < 1.0f) saw_vertical_split = true;
  CHECK(saw_vertical_split);
}

TEST(app_u15_real_frequency_and_fills) {
  const api::NavResult nav = test::load_nav("nav_root");
  // Real frequency mode sets show_real on chips and computes matchup-weighted frequencies for filtered ranges (U7-b7).
  GridOptions go;
  go.frequency_mode = FrequencyMode::kReal;
  const GridModel g = build_grid(nav.node, go);
  CHECK(!g.actions.empty());
  for (const auto& a : g.actions) {
    CHECK(a.freq_real.has_value());
    CHECK(a.show_real);
  }
  CHECK(grid_heading(g, go.mode, Units::kChips, FrequencyMode::kReal).find("real freq") != std::string::npos);

  // All 5 cell fill modes + normalize_weights.
  for (const CellFill cf :
       {CellFill::kRangeHeight, CellFill::kFull, CellFill::kOpacity, CellFill::kSquareSize, CellFill::kBarWidth}) {
    GridOptions fo;
    fo.cell_fill = cf;
    fo.normalize_weights = true;
    const GridModel fg = build_grid(nav.node, fo);
    float max_h = 0, max_w = 0, max_a = 0;
    for (const auto& c : fg.cells) {
      if (c.state != CellState::kInRange) continue;
      max_h = std::max(max_h, c.fill_h);
      max_w = std::max(max_w, c.fill_w);
      max_a = std::max(max_a, c.fill_alpha);
      CHECK(c.fill_x >= 0.0f && c.fill_y >= 0.0f && c.fill_x + c.fill_w <= 1.001f && c.fill_y + c.fill_h <= 1.001f);
      if (cf == CellFill::kSquareSize) CHECK_NEAR(c.fill_w, c.fill_h, 1e-5);
      if (cf == CellFill::kFull) CHECK_NEAR(c.fill_h, 1.0f, 1e-5);
    }
    if (cf == CellFill::kRangeHeight) CHECK_NEAR(max_h, 1.0f, 1e-4);
    if (cf == CellFill::kBarWidth) CHECK_NEAR(max_w, 1.0f, 1e-4);
    if (cf == CellFill::kOpacity) CHECK_NEAR(max_a, 1.0f, 1e-4);
  }
}

TEST(app_u15_size_grouping_and_node_table) {
  api::NodeView n = test::load_nav("nav_root").node;
  // Synthetic 4-action node: Bet 18 (33%), Bet 44 (80%), Bet 82 (150%), Check.
  auto mk_act = [](api::ActionKind kind, int64_t street_to, double pf, const char* tok, const char* lbl) {
    api::Action a;
    a.kind = kind;
    a.street_to = street_to;
    a.total_commit = street_to;
    a.pot_fraction = pf;
    a.token = tok;
    a.label = lbl;
    return a;
  };
  n.header.actions = {
      mk_act(api::ActionKind::kCheck, 0, 0.0, "X", "Check"),
      mk_act(api::ActionKind::kBet, 18, 0.327, "B18", "Bet 18"),
      mk_act(api::ActionKind::kBet, 44, 0.80, "B44", "Bet 44"),
      mk_act(api::ActionKind::kBet, 82, 1.49, "B82", "Bet 82"),
  };
  n.strategy.assign(4 * size_t(kNumCombos), 0.25f);
  n.action_ev.assign(4 * size_t(kNumCombos), 25.0f);
  n.action_freq_real.clear();

  GridOptions o;
  o.size_grouping = SizeGrouping::kAll;
  CHECK_EQ(build_grid(n, o).actions.size(), size_t(4));

  o.size_grouping = SizeGrouping::kBucket;
  const GridModel gb = build_grid(n, o);
  CHECK_EQ(gb.actions.size(), size_t(4));  // Overbet, Medium, Small, Check

  o.size_grouping = SizeGrouping::kSimple;
  const GridModel gs = build_grid(n, o);
  CHECK_EQ(gs.actions.size(), size_t(2));  // Bet (3 actions merged), Check
  CHECK_EQ(gs.actions[0].group_actions.size(), size_t(3));
  CHECK_NEAR(gs.actions[0].freq, 0.75, 1e-3);
  CHECK_NEAR(gs.actions[1].freq, 0.25, 1e-3);

  // ViewState codec round-trip for size_grouping and kStrategyReact.
  ViewState v;
  v.mode = ViewMode::kStrategyReact;
  v.size_grouping = SizeGrouping::kSimple;
  const std::string enc = v.encode();
  CHECK(enc.find("mode=strategy_react") != std::string::npos);
  CHECK(enc.find("group=simple") != std::string::npos);
  const ViewState dec = ViewState::decode(enc);
  CHECK(dec.mode == ViewMode::kStrategyReact);
  CHECK(dec.size_grouping == SizeGrouping::kSimple);

  // Copy Node Table TSV.
  const std::string tsv = node_table_tsv(n, o);
  CHECK(tsv.starts_with("hand\tcombos\tweight\t"));
  CHECK(tsv.find("\tEV\tEq\tEQR\n") != std::string::npos);
  int rows = 0;
  for (const char ch : tsv) rows += (ch == '\n');
  CHECK(rows > 20);
}

TEST(app_u15_node_cache_and_prefetch) {
  // Unit test NodeCache directly: LRU eviction, superset field hit, stale-generation guard.
  NodeCache cache(2);
  auto mk = [](const char* p) {
    auto r = std::make_shared<api::NavResult>();
    r->node.header.path = p;
    return r;
  };
  const uint64_t g1 = cache.generation();
  cache.put(g1, "-", {mk("-"), api::kStrategy | api::kReach | api::kValues, false, {}});
  cache.put(g1, "X", {mk("X"), api::kStrategy | api::kReach, false, {}});
  CHECK_EQ(cache.size(), size_t(2));
  CHECK(cache.get("-", api::kStrategy).has_value());     // promotes "-" to MRU
  CHECK(!cache.get("X", api::kEquity).has_value());      // missing field -> miss
  CHECK(!cache.get("-", api::kStrategy, true).has_value());  // require_react=true -> miss
  cache.put(g1, "B18", {mk("B18"), api::kStrategy, false, {}});  // evicts LRU ("X")
  CHECK_EQ(cache.size(), size_t(2));
  CHECK(!cache.contains(g1, "X", api::kStrategy));
  CHECK(cache.contains(g1, "-", api::kStrategy));
  const uint64_t g2 = cache.invalidate();
  CHECK(g2 > g1);
  CHECK_EQ(cache.size(), size_t(0));
  cache.put(g1, "-", {mk("-"), api::kStrategy, false, {}});  // stale generation ignored
  CHECK_EQ(cache.size(), size_t(0));

  // BrowserModel stopped prefetch populates direct children into NodeCache.
  auto job = solved_stub(5);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_prefetch_enabled(true);
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  // Wait briefly for background prefetch of root's children.
  for (int i = 0; i < 100 && b.prefetched_count() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(b.prefetched_count() >= 1);
  const uint64_t hits_before = b.cache_hits();
  const uint64_t sent_before = b.queries_sent();
  b.take_action(0);  // child of root should hit prefetched cache immediately
  CHECK(b.cache_hits() > hits_before);
  CHECK_EQ(b.queries_sent(), sent_before);
}

TEST(app_u15_line_memory) {
  auto job = solved_stub(5);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  // Navigate to X/B18/C/D8d/X
  b.go_to("X/B18/C/D8d/X");
  CHECK(settle(b, ui));
  CHECK(b.snapshot()->node().header.path == "X/B18/C/D8d/X");

  // Rebranch box 0 (root) from X to B18 with line_memory ON: suffix B18/C/D8d/X is illegal after B18 -> truncates
  // cleanly to B18 with a notice instead of leaving an error.
  b.set_line_memory(true);
  const auto& root_acts = b.snapshot()->nav->line[0].actions;
  int b18_idx = -1;
  for (size_t i = 0; i < root_acts.size(); ++i)
    if (root_acts[i].token == "B18") b18_idx = int(i);
  CHECK(b18_idx >= 0);
  b.rebranch(0, b18_idx);
  CHECK(settle(b, ui));
  CHECK(b.error().ok());
  CHECK(b.snapshot()->node().header.path == "B18");
  CHECK(!b.notice().empty());

  // With line_memory OFF, rebranch cuts immediately with no notice.
  b.go_to("X/B18/C/D8d/X");
  CHECK(settle(b, ui));
  b.set_line_memory(false);
  b.rebranch(0, b18_idx);
  CHECK(settle(b, ui));
  CHECK(b.snapshot()->node().header.path == "B18");
  CHECK(b.notice().empty());
}

TEST(app_u15_settings_v6_and_workspace_auto_refresh) {
  // Settings schema 6 round-trip.
  Settings s;
  s.appearance.cell_fill = CellFill::kSquareSize;
  s.appearance.normalize_weights = true;
  s.data.frequency_mode = FrequencyMode::kReal;
  s.data.line_memory = false;
  s.data.auto_refresh_values = false;
  const std::string j = s.to_json();
  CHECK(j.find("isolver.settings/6") != std::string::npos);
  const Settings back = Settings::from_json(j);
  CHECK(back == s);

  // v5 -> v6 migration keeps defaults and maps legacy fill_by_weight=false -> CellFill::kFull.
  const Settings v5 = Settings::from_json(R"({"schema":"isolver.settings/5","appearance":{"fill_by_weight":false}})");
  CHECK(v5.appearance.cell_fill == CellFill::kFull);
  CHECK(v5.data.line_memory);
  CHECK(v5.data.auto_refresh_values);

  // Workspace: auto-refresh values toggles JobModel::value_refresh().enabled based on tab + value view + setting.
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  Settings ws_set;
  ws_set.data.graph.ev = false;
  ws_set.data.auto_refresh_values = true;
  Workspace ws(env, ws_set);
  CHECK(!ws.job().value_refresh().enabled);  // starts on Tree tab
  ws.set_tab(Tab::kBrowser);
  CHECK(!ws.job().value_refresh().enabled);  // Strategy mode + graph EV off
  CHECK(ws.perform("view.mode.eqr").ok());
  CHECK(ws.job().value_refresh().enabled);   // EQR value view on Browser tab -> auto-refresh on!
  CHECK(ws.perform("view.mode.compare_ev").ok());
  CHECK(ws.job().value_refresh().enabled);
  CHECK(ws.perform("view.freq.real").ok());
  CHECK(ws.is_on("view.freq.real") && !ws.is_on("view.freq.combo"));
  CHECK(ws.perform("view.cell.opacity").ok());
  CHECK(ws.is_on("view.cell.opacity") && !ws.is_on("view.cell.range_height"));
  ws_set.data.auto_refresh_values = false;
  ws.apply_settings(ws_set);
  CHECK(!ws.job().value_refresh().enabled);
}
