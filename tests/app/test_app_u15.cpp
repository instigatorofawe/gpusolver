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
#include "app/node_lock.hpp"
#include "app/pk_combo.hpp"
#include "app/preflop.hpp"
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

  // Heat scale is diverging centred at 0, with minimum floor (1% pot, or 1.0 chip when pot == 0).
  const HeatScale sc = value_scale(nav.node, o);
  CHECK(sc.kind == HeatScale::Kind::kDiverging);
  CHECK_NEAR(sc.centre, 0.0, 1e-12);
  CHECK_NEAR(sc.lower, -sc.upper, 1e-12);
  const HeatScale tiny_pot =
      value_heat_scale(ViewMode::kCompareEv, {1e-6, -1e-6}, 0.0, 55.0, HeatScale::Palette::kStandard);
  CHECK_NEAR(tiny_pot.upper, 0.55, 1e-9);
  CHECK_NEAR(tiny_pot.lower, -0.55, 1e-9);
  const HeatScale tiny_zero =
      value_heat_scale(ViewMode::kCompareEv, {1e-6, -1e-6}, 0.0, 0.0, HeatScale::Palette::kStandard);
  CHECK_NEAR(tiny_zero.upper, 1.0, 1e-9);
  CHECK_NEAR(tiny_zero.lower, -1.0, 1e-9);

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

  // Inject non-zero junk into opp_reach for a board-blocked combo to verify m5 masking.
  const CardMask board = board_mask(child0->header.board);
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & board) {
      child0->reach[size_t(opp) * size_t(kNumCombos) + size_t(c)] = 999.0f;
      break;
    }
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
  for (int c = 0; c < kNumCombos; c += 31) {
    if (combo_mask(c) & board) continue;
    double tot = 0, call_num = 0;
    for (int o = 0; o < kNumCombos; ++o) {
      if ((combo_mask(o) & board) || (combo_mask(o) & combo_mask(c))) continue;
      if (!present_at(*child0, opp, o)) continue;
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

  // m6: cell_descriptions() must aggregate Strategy+React sub-bands and never duplicate hero action labels.
  const auto descs = cell_descriptions(gm);
  CHECK_EQ(descs.size(), gm.cells.size());
  CHECK(!gm.actions.empty());
  const std::string& first_label = gm.actions[0].label;
  for (size_t k = 0; k < gm.cells.size(); ++k) {
    if (gm.cells[k].state != CellState::kInRange) continue;
    const size_t first = descs[k].find(first_label);
    if (first != std::string::npos) {
      CHECK(descs[k].find(first_label, first + first_label.size()) == std::string::npos);
    }
  }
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

  // U7-b7 / m3: validate filtered + action-weighted real frequency math against direct brute-force summation.
  {
    std::vector<uint8_t> mask(size_t(kNumCombos), 0);
    std::vector<double> weights(size_t(kNumCombos), 0.0);
    for (int c = 0; c < kNumCombos; ++c) {
      if (c % 3 == 0) {
        mask[size_t(c)] = 1;
        weights[size_t(c)] = (c % 2 == 0) ? 0.75 : 0.25;
      }
    }
    const auto chips = action_chips(nav.node, go, &mask, &weights);
    CHECK_EQ(chips.size(), nav.node.header.actions.size());
    const int actor = nav.node.header.actor;
    const int opp = 1 - actor;
    const float* reach = hand_row(nav.node.reach, actor);
    const float* opp_reach = hand_row(nav.node.reach, opp);
    CHECK(reach && opp_reach);
    const CardMask bmask = board_mask(nav.node.header.board);
    std::vector<float> opp_clean(size_t(kNumCombos), 0.0f);
    for (int d = 0; d < kNumCombos; ++d)
      if (present_at(nav.node, opp, d) && !(combo_mask(d) & bmask)) opp_clean[size_t(d)] = opp_reach[d];
    const auto mvec = matchups(opp_clean.data(), bmask);
    double total_mass = 0.0;
    std::vector<double> act_mass(nav.node.header.actions.size(), 0.0);
    for (int c = 0; c < kNumCombos; ++c) {
      if (!mask[size_t(c)] || !present_at(nav.node, actor, c) || (combo_mask(c) & bmask)) continue;
      const double mass = double(reach[c]) * weights[size_t(c)] * mvec[size_t(c)];
      if (mass <= 0.0) continue;
      total_mass += mass;
      for (size_t a = 0; a < nav.node.header.actions.size(); ++a) {
        act_mass[a] += mass * double(nav.node.strategy[a * size_t(kNumCombos) + size_t(c)]);
      }
    }
    CHECK(total_mass > 0.0);
    double sum_real = 0.0;
    for (const auto& chip : chips) {
      CHECK(chip.freq_real.has_value());
      CHECK_NEAR(*chip.freq_real, act_mass[size_t(chip.action)] / total_mass, 1e-6);
      sum_real += *chip.freq_real;
    }
    CHECK_NEAR(sum_real, 1.0, 1e-6);
  }

  // All 5 cell fill modes + normalize_weights (including M5 0.15 + 0.85 * w floor for kOpacity).
  for (const CellFill cf :
       {CellFill::kRangeHeight, CellFill::kFull, CellFill::kOpacity, CellFill::kSquareSize, CellFill::kBarWidth}) {
    GridOptions fo;
    fo.cell_fill = cf;
    fo.normalize_weights = true;
    const GridModel fg = build_grid(nav.node, fo);
    float max_h = 0, max_w = 0, max_a = 0, min_a = 1.0f;
    for (const auto& c : fg.cells) {
      if (c.state != CellState::kInRange) continue;
      max_h = std::max(max_h, c.fill_h);
      max_w = std::max(max_w, c.fill_w);
      max_a = std::max(max_a, c.fill_alpha);
      min_a = std::min(min_a, c.fill_alpha);
      CHECK(c.fill_x >= 0.0f && c.fill_y >= 0.0f && c.fill_x + c.fill_w <= 1.001f && c.fill_y + c.fill_h <= 1.001f);
      if (cf == CellFill::kSquareSize) CHECK_NEAR(c.fill_w, c.fill_h, 1e-5);
      if (cf == CellFill::kFull) CHECK_NEAR(c.fill_h, 1.0f, 1e-5);
    }
    if (cf == CellFill::kRangeHeight) CHECK_NEAR(max_h, 1.0f, 1e-4);
    if (cf == CellFill::kBarWidth) CHECK_NEAR(max_w, 1.0f, 1e-4);
    if (cf == CellFill::kOpacity) {
      CHECK_NEAR(max_a, 1.0f, 1e-4);
      CHECK(min_a >= 0.15f - 1e-5f);
    }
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

  // M1: incomparable field sets (kEquity = 16 followed by kActionValues = 8) must never be dropped.
  cache.put(g2, "-", {mk("-"), api::kStrategy | api::kReach | api::kEquity, false, {}});
  CHECK_EQ(cache.cached_fields("-"), api::kStrategy | api::kReach | api::kEquity);
  cache.put(g2, "-", {mk("-"), api::kStrategy | api::kReach | api::kActionValues, false, {}});
  CHECK(cache.get("-", api::kActionValues).has_value());
  // Putting a strict subset must not downgrade a richer entry.
  cache.put(g2, "-", {mk("-"), api::kStrategy, false, {}});
  CHECK(cache.get("-", api::kActionValues).has_value());

  // BrowserModel stopped prefetch populates direct children into NodeCache.
  auto job = solved_stub(5);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_prefetch_enabled(true);
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  // Wait for the background prefetch of every root child (generous: a loaded machine, e.g. ctest -j4 in a VM,
  // took longer than the old 0.5 s and the child taken below was not cached yet).
  const size_t children = b.snapshot() ? b.snapshot()->node().header.actions.size() : 1;
  for (int i = 0; i < 1000 && b.prefetched_count() < children; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(b.prefetched_count() >= 1);
  const uint64_t hits_before = b.cache_hits();
  const uint64_t sent_before = b.queries_sent();
  b.take_action(0);  // child of root should hit prefetched cache immediately
  CHECK(b.cache_hits() > hits_before);
  CHECK_EQ(b.queries_sent(), sent_before);

  // M1 end-to-end: visiting "-" in Equity then Compare accumulates kEquity | kActionValues so neither misses again.
  b.go_to("-");
  CHECK(settle(b, ui));
  b.set_mode(ViewMode::kEquity);
  CHECK(settle(b, ui));
  b.set_mode(ViewMode::kCompareEv);
  CHECK(settle(b, ui));
  b.go_to("X");
  CHECK(settle(b, ui));
  const uint64_t sent_cmp = b.queries_sent();
  b.go_to("-");
  CHECK_EQ(b.queries_sent(), sent_cmp);  // Compare cache hit
  b.set_mode(ViewMode::kEquity);
  CHECK_EQ(b.queries_sent(), sent_cmp);  // kEquity preserved in cache union
  CHECK(!b.snapshot()->node().equity.empty());

  // m7: flop-street prefetch strips kEquity so background flop prefetch never stalls on ~100 ms equity passes.
  b.invalidate_cache();
  b.set_mode(ViewMode::kStrategy);
  b.set_extra_fields(api::kEquity);
  b.go_to("-");
  CHECK(settle(b, ui));
  const uint64_t pf0 = b.prefetched_count();
  for (int i = 0; i < 100 && b.prefetched_count() < pf0 + 2; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(b.prefetched_count() >= pf0 + 2);
  b.set_extra_fields(0);
  const uint64_t sent_pf = b.queries_sent();
  b.go_to("X");
  CHECK_EQ(b.queries_sent(), sent_pf);  // served from flop prefetch without kEquity
  CHECK(b.snapshot()->node().equity.empty());
}

TEST(app_u15_strategy_react_cancel_not_cached) {
  // M2: cancelling Strategy+React queries mid-flight while solving must never cache a corrupted has_react entry
  // with missing decision children.
  auto job = std::make_unique<JobModel>("hu_postflop_stub");
  const std::string spot = test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"));
  const auto doc = SpotDocument::parse(spot);
  api::EngineOptions eo;
  eo.engine_id = "hu_postflop_stub";
  CHECK(job->build(doc->spot_json, eo).ok());
  for (int i = 0; i < 200; ++i) {
    job->poll();
    if (job->state() == api::JobState::kReady) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  api::Targets t;
  t.max_iterations = 400;
  t.target_metric = 0;
  CHECK(job->go(t).ok());

  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_mode(ViewMode::kStrategyReact);
  b.set_source(job->solution());
  for (int i = 0; i < 15; ++i) {
    b.go_to(i % 2 == 0 ? "-" : "X");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ui.drain();
  }
  job->stop();
  for (int i = 0; i < 400; ++i) {
    job->poll();
    if (job->state() == api::JobState::kStopped || job->state() == api::JobState::kFinished) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  b.go_to("-");
  CHECK(settle(b, ui));
  const auto* snap = b.snapshot();
  CHECK(snap != nullptr && snap->has_react);
  CHECK_EQ(snap->react_children.size(), snap->node().header.actions.size());
  for (const auto& ch : snap->react_children) {
    CHECK(ch != nullptr && ch->status.ok());
  }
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

  // m3: D15 line memory positive path — build a 2-bet flop tree ("33,75") on the real engine (build only)
  // and rebranch root bet size while keeping the legal downstream turn suffix "C/D8d/X".
  std::string two_bet_spot = test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"));
  const size_t pos = two_bet_spot.find("\"bet\": \"33\"");
  CHECK(pos != std::string::npos);
  two_bet_spot.replace(pos, 11, "\"bet\": \"33,75\"");
  const auto doc2 = SpotDocument::parse(two_bet_spot);
  CHECK(doc2.has_value());
  auto job2 = std::make_unique<JobModel>("hu_postflop");
  api::EngineOptions eo2;
  eo2.engine_id = "hu_postflop";
  eo2.engine_json = R"({"backend":"cpu"})";
  CHECK(job2->build(doc2->spot_json, eo2).ok());
  for (int i = 0; i < 600; ++i) {
    job2->poll();
    if (job2->state() == api::JobState::kReady) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(job2->state() == api::JobState::kReady);
  BrowserModel b2(ui.poster());
  b2.set_line_memory(true);
  b2.set_source(job2->solution());
  CHECK(settle(b2, ui));
  const auto& r2 = b2.snapshot()->nav->line[0].actions;
  std::string small_tok, big_tok;
  int big_idx = -1;
  for (size_t i = 0; i < r2.size(); ++i) {
    if (r2[i].kind == api::ActionKind::kBet) {
      if (small_tok.empty())
        small_tok = r2[i].token;
      else {
        big_tok = r2[i].token;
        big_idx = int(i);
      }
    }
  }
  CHECK(!small_tok.empty() && !big_tok.empty() && big_idx >= 0);
  b2.go_to(small_tok + "/C/D8d/X");
  CHECK(settle(b2, ui));
  CHECK(b2.snapshot()->node().header.path == small_tok + "/C/D8d/X");
  b2.rebranch(0, big_idx);
  CHECK(settle(b2, ui));
  CHECK(b2.error().ok());
  CHECK(b2.snapshot()->node().header.path == big_tok + "/C/D8d/X");
  CHECK(b2.notice().empty());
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
  // M3: view_options synced with per-window appearance unchecks Square size when view.cell.full runs.
  {
    Settings sq = ws_set;
    sq.appearance.cell_fill = CellFill::kSquareSize;
    ws.apply_settings(sq);
    const auto opts_sq =
        view_options(sq, ws.browser().appearance().effective_cell_fill(), ws.browser().appearance().normalize_weights);
    CHECK(opts_sq.size() >= 4 && opts_sq[1].checked);
    CHECK(ws.perform("view.cell.full").ok());
    const auto opts_full =
        view_options(sq, ws.browser().appearance().effective_cell_fill(), ws.browser().appearance().normalize_weights);
    CHECK(opts_full.size() >= 4 && !opts_full[1].checked);
  }
  // n2: Workspace::set_panels syncs value_refresh when Graph EV is enabled.
  {
    Settings gv = ws_set;
    gv.data.graph.ev = true;
    gv.data.auto_refresh_values = true;
    ws.apply_settings(gv);
    CHECK(ws.perform("view.mode.strategy").ok());
    CHECK(ws.job().value_refresh().enabled);
    Workspace::Panels p = ws.panels();
    p.node = false;
    ws.set_panels(p);
    CHECK(!ws.job().value_refresh().enabled);
    p.node = true;
    ws.set_panels(p);
    CHECK(ws.job().value_refresh().enabled);
  }
  ws_set.data.auto_refresh_values = false;
  ws.apply_settings(ws_set);
  CHECK(!ws.job().value_refresh().enabled);
}

TEST(app_u15_lock_requery_and_manual_refresh_no_double_query) {
  // m3 (lock re-query) & m8 (manual Refresh while stopped must not trigger a redundant tick() cache wipe/requery).
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  const auto spot = SpotDocument::parse(test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot")));
  CHECK(spot.has_value());
  Settings st;
  Workspace ws(env, st, *spot);
  ws.set_tab(Tab::kBrowser);
  CHECK(ws.perform("tree.build").ok());
  // Generous waits (they end as soon as the state is reached): under ctest -j4 in a small VM the old 1 s / 2 s
  // limits ran out, the job was still solving, and the lock apply below was refused.
  for (int i = 0; i < 2000; ++i) {
    ws.tick();
    ui.drain();
    if (ws.job().state() == api::JobState::kReady) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(ws.job().state() == api::JobState::kReady);
  api::Targets tgt;
  tgt.max_iterations = 5;
  tgt.target_metric = 0;
  CHECK(ws.job().go(tgt).ok());
  for (int i = 0; i < 4000; ++i) {
    ws.tick();
    ui.drain();
    if (ws.job().state() == api::JobState::kFinished || ws.job().state() == api::JobState::kStopped) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(settle(ws.browser(), ui));
  ws.tick();
  ui.drain();
  CHECK(settle(ws.browser(), ui));

  // m8: manual nav.refresh while stopped populates cache; subsequent tick() must NOT wipe cache or re-query.
  CHECK(ws.perform("nav.refresh").ok());
  CHECK(settle(ws.browser(), ui));
  const uint64_t sent_after_refresh = ws.browser().queries_sent();
  const size_t cache_after_refresh = ws.browser().cache_size();
  CHECK(cache_after_refresh >= 1);
  ws.tick();
  ui.drain();
  ws.tick();
  ui.drain();
  CHECK_EQ(ws.browser().queries_sent(), sent_after_refresh);
  CHECK(ws.browser().cache_size() >= cache_after_refresh);

  // m3: apply_locks invalidates NodeCache and re-queries BrowserModel; clear_locks does the same.
  const auto& root = ws.browser().snapshot()->node();
  LockDoc ldoc;
  LockEntry le;
  le.path = "-";
  le.lock = true;
  for (const auto& a : root.header.actions) le.actions.push_back(a.token);
  le.strategy.assign(root.header.actions.size() * size_t(kNumCombos), 0.0f);
  for (int c = 0; c < kNumCombos; ++c) le.strategy[size_t(c)] = 1.0f;  // 100% action 0
  le.combos.assign(size_t(kNumCombos), 1);
  ldoc.locks.push_back(le);

  const uint64_t sent_before_lock = ws.browser().queries_sent();
  const auto lr = ws.apply_locks(format_locks_json(ldoc));
  CHECK(lr.applied);
  CHECK(ws.browser().queries_sent() > sent_before_lock);
  CHECK(settle(ws.browser(), ui));
  CHECK(!ws.locks_doc().empty());

  const uint64_t sent_before_clear = ws.browser().queries_sent();
  CHECK(ws.clear_locks().ok());
  CHECK(ws.browser().queries_sent() > sent_before_clear);
  CHECK(settle(ws.browser(), ui));
  CHECK(ws.locks_doc().empty());
}

TEST(app_u15_value_refresh_survives_a_new_job) {
  // Review fix: the job is replaced on an engine switch (MC7) and on parking; the new job starts with value
  // refresh off and Workspace must switch it on again (it used to compare against a cached flag).
  const auto hu = SpotDocument::parse(test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot")));
  CHECK(hu.has_value());
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.force_engine_id = true;
  env.post_to_ui = ui.poster();
  Settings st;
  st.data.auto_refresh_values = true;
  Workspace ws(env, st, *hu);
  ws.set_tab(Tab::kBrowser);
  CHECK(ws.perform("view.mode.ev").ok());
  CHECK(ws.job().value_refresh().enabled);
  const std::string pf = preflop_document(find_preflop_preset(preflop_presets().front().key)->setup).spot_json;
  ws.document().update("to preflop", [&](SpotDocument& d) { d.spot_json = pf; });
  CHECK(ws.perform("tree.build").ok());
  CHECK(ws.job().engine_id() == "nlhe_mccfr_stub");
  CHECK(ws.job().value_refresh().enabled);
  for (int i = 0; i < 400 && ws.job().state() == gs::api::JobState::kBuilding; ++i) {
    ui.drain();
    ws.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ws.document().update("to hu", [&](SpotDocument& d) { d.spot_json = hu->spot_json; });
  CHECK(ws.perform("tree.build").ok());
  CHECK(ws.job().engine_id() == "hu_postflop_stub");
  CHECK(ws.job().value_refresh().enabled);
}
