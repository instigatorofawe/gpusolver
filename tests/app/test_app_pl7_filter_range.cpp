// PL7c & PL7d (docs/design/plo_ui.md §5, §6, §9.1, §10.2): PLO filters, Range Explorer, DistributionGraph,
// Copy Range, and PLO Range Editor (RangeSheet) app-core tests.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "app/deep_link.hpp"
#include "app/filter_set.hpp"
#include "app/game_chooser.hpp"
#include "app/plo_browser.hpp"
#include "app/plo_range_sheet.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "app/settings.hpp"
#include "app/tree_tab_model.hpp"
#include "app/view_state.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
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
  RefHolder(RefHolder&& o) noexcept : p(o.p) { o.p = nullptr; }
  RefHolder& operator=(RefHolder&& o) noexcept {
    if (this != &o) {
      if (p) gs_api_job_release(p);
      p = o.p;
      o.p = nullptr;
    }
    return *this;
  }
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

struct SolvedJob {
  RefHolder job;
  SolutionRef sol;
};

SolvedJob solve_small_plo4(const std::string& spot) {
  api::Status st;
  SolvedJob out;
  out.job.p = api::job_create("hu_postflop_omaha", st);
  if (!out.job.p || !st.ok()) return out;
  api::EngineOptions eo;
  eo.engine_id = "hu_postflop_omaha";
  eo.threads = 2;
  if (!out.job.p->build(spot, eo).ok()) return out;
  if (wait_job(*out.job.p, {api::JobState::kReady}).state != api::JobState::kReady) return out;
  api::Targets tg;
  tg.target_metric = 0;
  tg.max_iterations = 6;
  if (!out.job.p->go(tg).ok()) return out;
  if (wait_job(*out.job.p, {api::JobState::kFinished}).state != api::JobState::kFinished) return out;
  out.sol = adopt_solution(out.job.p->solution());
  return out;
}

}  // namespace

// ---- PL7c: FilterSet, suit-class chips, custom groups, last-valid retention --------------------------------

TEST(app_pl7_filter_plo_chips_and_last_valid) {
  // Variant suit-class chips: PLO4 has ds/ss/r/3s/m; PLO5 drops r; PLO6 has ds/ts/3s/m.
  const auto c4 = plo_suit_chips("plo4");
  const auto c5 = plo_suit_chips("plo5");
  const auto c6 = plo_suit_chips("plo6");
  CHECK_EQ(c4.size(), size_t(5));
  CHECK(c4[0].key == "ds" && c4[1].key == "ss" && c4[2].key == "r" && c4[3].key == "3s" && c4[4].key == "m");
  CHECK_EQ(c5.size(), size_t(4));
  CHECK_EQ(c6.size(), size_t(4));
  CHECK(c6[1].key == "ts");

  // Every suit chip's PL2 pattern parses cleanly for its variant.
  for (const auto& c : c4) CHECK(api::parse_hand_range("plo4", c.pl2).status.ok());
  for (const auto& c : c5) CHECK(api::count_hands("plo5", c.pl2).status.ok());

  // Suit-class chips act as a separate filter clause ANDed with typed / picks.
  FilterSet f;
  CHECK(f.empty());
  f = toggled_suit_class(f, PloSuitChip::kDs);
  CHECK(!f.empty());
  CHECK_EQ(f.suit_classes, uint8_t(1u << uint8_t(PloSuitChip::kDs)));
  PloFilterText pt = plo_filter_text(f, "plo4");
  CHECK(pt.error.empty());
  CHECK(pt.text == "{$ds}");
  CHECK(api::check_hand_filter("plo4", pt.text).status.ok());

  // Combining typed PL2 + suit-class chip + picks.
  f.typed = "AA**";
  pt = plo_filter_text(f, "plo4");
  CHECK(pt.error.empty());
  CHECK(pt.text == "{AA**} && {$ds}");
  CHECK(api::check_hand_filter("plo4", pt.text).status.ok());

  // Multiple suit chips OR together in the suit clause (`$ds,$ss`).
  f = toggled_suit_class(f, PloSuitChip::kSs);
  pt = plo_filter_text(f, "plo4");
  CHECK(pt.error.empty());
  CHECK(pt.text.find("$ds,$ss") != std::string::npos);
  CHECK(api::check_hand_filter("plo4", pt.text).status.ok());

  // Compound outer-grammar expression with `{...}` PL2 term.
  FilterSet compound;
  compound.typed = "{AA**,KK**} && made:top_set";
  compound = toggled_suit_class(compound, PloSuitChip::kDs);
  pt = plo_filter_text(compound, "plo4");
  CHECK(pt.error.empty() && !pt.whole_pl2);
  CHECK(api::check_hand_filter("plo4", pt.text).status.ok());
  CHECK(plo_filter_caption(compound, pt, "plo4").find("ds") != std::string::npos);

  // ViewState and deep-link round-trip preserves suit_classes while keeping NLHE encoding identical.
  {
    ViewState v;
    v.tab = Tab::kBrowser;
    v.filter = toggled_suit_class(FilterSet{}, PloSuitChip::kDs);
    const std::string enc = v.encode();
    CHECK(enc.find("&sc=") != std::string::npos);
    CHECK(ViewState::decode(enc).filter == v.filter);
    const std::string lnk = encode_link_view(v);
    CHECK(decode_link_view(lnk).filter == v.filter);

    ViewState nlhe;
    nlhe.tab = Tab::kBrowser;
    nlhe.filter.typed = "A";
    CHECK(nlhe.encode().find("&sc=") == std::string::npos);
  }

  // Per-family custom groups: every PLO default parses cleanly and expands inside PLO filters.
  const CustomGroups plo_def = default_plo_custom_groups();
  CHECK_EQ(plo_def.size(), size_t(5));
  for (const auto& g : plo_def) {
    CHECK(api::check_hand_filter("plo4", g.expression).status.ok());
    CHECK(api::parse_hand_range("plo4", g.expression).status.ok());
  }
  const CustomParse cp_ok = parse_plo_custom_groups(custom_groups_text(plo_def), "plo4");
  CHECK(cp_ok.errors.empty() && cp_ok.groups == plo_def);
  const CustomParse cp_bad = parse_plo_custom_groups("Bad; AKs\nCycleA; \"CycleB\"\nCycleB; \"CycleA\"", "plo4");
  CHECK(cp_bad.errors.size() >= 2);

  FilterSet f_cust = toggled_pick(FilterSet{}, "custom:Double-suited aces", false);
  const PloFilterText pt_cust = plo_filter_text(f_cust, "plo4", plo_def);
  CHECK(pt_cust.error.empty());
  CHECK(api::check_hand_filter("plo4", pt_cust.text).status.ok());

  FilterSet f_q;
  f_q.typed = "\"AAxx\" && made:top_set";
  const PloFilterText pt_q = plo_filter_text(f_q, "plo4", plo_def);
  CHECK(pt_q.error.empty());
  CHECK(api::check_hand_filter("plo4", pt_q.text).status.ok());

  // Settings JSON round-trip keeps NLHE custom and PLO plo_custom separate.
  {
    Settings s;
    s.data.explorer.custom = {{"TRASH", "nothing && no_draw"}};
    s.data.explorer.plo_custom = {{"BigAces", "AA:$ds"}};
    const Settings back = Settings::from_json(s.to_json());
    CHECK(back.data.explorer.custom == s.data.explorer.custom);
    CHECK(back.data.explorer.plo_custom == s.data.explorer.plo_custom);
  }

  // LiveFilterEditor (plo_ui.md D-8): retains last valid clause while typing invalid text, drops on commit.
  {
    LiveFilterEditor ed;
    CHECK(ed.edit("AA**:$ds", true, "plo4", plo_def));
    CHECK(ed.error().empty() && !ed.using_last_valid());
    CHECK(ed.committed().typed == "AA**:$ds");

    // Incomplete / invalid edit while typing keeps last valid committed filter!
    CHECK(!ed.edit("AA**:$ds && (made:", true, "plo4", plo_def));
    CHECK(!ed.error().empty() && ed.using_last_valid());
    CHECK(ed.committed().typed == "AA**:$ds");

    // Committing while invalid drops the typed clause (suit chips stay).
    FilterSet with_chip = toggled_suit_class(ed.committed(), PloSuitChip::kDs);
    ed.set_committed(with_chip);
    CHECK(!ed.edit("AKs", true, "plo4", plo_def));
    CHECK(ed.using_last_valid() && ed.committed().typed == "AA**:$ds");
    CHECK(ed.commit(true, "plo4", plo_def));
    CHECK(!ed.using_last_valid());
    CHECK(ed.committed().typed.empty());
    CHECK_EQ(ed.committed().suit_classes, uint8_t(1u << uint8_t(PloSuitChip::kDs)));

    // Suit symbol normalization in filter field.
    CHECK(ed.edit("A♠K♠**", true, "plo4", plo_def));
    CHECK(ed.converted_suits() && ed.draft() == "AsKs**");
    CHECK(ed.error().empty());

    // NLHE also retains last valid while typing and drops on commit.
    LiveFilterEditor nlhe_ed;
    CHECK(nlhe_ed.edit("top_pair", false, "nlhe", {}));
    CHECK(nlhe_ed.committed().typed == "top_pair");
    CHECK(!nlhe_ed.edit("top_pair && (", false, "nlhe", {}));
    CHECK(nlhe_ed.using_last_valid() && nlhe_ed.committed().typed == "top_pair");
    CHECK(nlhe_ed.commit(false, "nlhe", {}));
    CHECK(nlhe_ed.committed().typed.empty());
  }
}

// ---- PL7c: Range Explorer (`plo/1`), DistributionGraph (`eqq:256`), Copy Range -----------------------------

TEST(app_pl7_explorer_graph_copy_range) {
  // Small real PLO4 turn solve on hu_postflop_omaha (has made hands, draws, flags, equity, EV).
  const std::string spot =
      R"({"schema":"gs.spot/2","game":{"variant":"plo4","limit":"pl","bb":2,"chip_unit":1},"start":{"street":"turn",)"
      R"("board":"Kh7h2c9s","pot":20},"seats":[{"id":"BB","stack":60,"range":"AA**,KK**,AhQh**,JT98"},)"
      R"({"id":"BTN","stack":60,"range":"AA**,QQ**,KhJh**,T987"}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
      R"("raise_cap":[1,1,1],"cap_mode":"max","sizes":{"turn":[{"seat":"BB","bet":"pot","raise":"pot"},)"
      R"({"seat":"BTN","bet":"pot","raise":"pot"}],"river":[{"seat":"BB","bet":"pot","raise":"pot"},)"
      R"({"seat":"BTN","bet":"pot","raise":"pot"}]}}})";

  SolvedJob sj = solve_small_plo4(spot);
  SolutionRef sol = sj.sol;
  CHECK(bool(sol));
  if (!sol) return;

  api::NodeQuery nq;
  nq.path = "-";
  nq.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity;
  const api::NavResult nav = sol->navigate(nq);
  CHECK(nav.status.ok());
  if (!nav.status.ok()) return;
  const api::NodeView& node = nav.node;
  const api::Capabilities caps = sol->capabilities();

  // 1. HandClassTable totals for OOP (seat 0).
  PloBrowserState table_state;
  GridOptions gopt;
  gopt.seat = 0;
  table_state.sync_node("sol_turn", node, &caps, gopt, "", false, to_api_custom_groups(default_plo_custom_groups()));
  CHECK(table_state.run_sync(*sol) > 0);
  CHECK(table_state.table().totals().has_value());
  const double table_total_reach = table_state.table().totals()->reach;
  CHECK(table_total_reach > 0.0);

  // 2. PLO Range Explorer (`plo/1` Made hands, Draws, Flags, Equity, EV, Custom).
  ExplorerSettings est;
  const PloExplorerData edata = query_plo_explorer(*sol, node, "", est);
  PloExplorerInput ein;
  ein.settings = est;
  const RangeExplorer rex = plo_range_explorer(&node, edata, ein);
  CHECK(rex.empty_text.empty());
  CHECK_EQ(rex.seat_names.size(), size_t(2));

  auto find_group = [&](std::string_view id) -> const ExplorerGroup* {
    for (const auto& g : rex.groups)
      if (g.id == id) return &g;
    return nullptr;
  };
  const ExplorerGroup* made_g = find_group("made");
  const ExplorerGroup* draw_g = find_group("draw");
  const ExplorerGroup* flag_g = find_group("flag");
  const ExplorerGroup* eq_g = find_group("eq");
  const ExplorerGroup* custom_g = find_group("custom");
  CHECK(made_g != nullptr && !made_g->rows.empty());
  CHECK(draw_g != nullptr && !draw_g->rows.empty());
  CHECK(flag_g != nullptr && !flag_g->rows.empty());
  CHECK(eq_g != nullptr && !eq_g->rows.empty());
  CHECK(custom_g != nullptr && custom_g->rows.size() == est.plo_custom.size());
  if (!made_g || !draw_g || !flag_g || !eq_g || !custom_g) return;

  // Explorer Made hands sum matches HandClassTable totals!
  double made_sum_oop = 0.0;
  for (const auto& r : made_g->rows) made_sum_oop += r.seats[0].combos;
  CHECK(std::abs(made_sum_oop - table_total_reach) < 1e-3);

  // Explorer Draws sum also matches HandClassTable totals (exclusive draw classes)!
  double draw_sum_oop = 0.0;
  for (const auto& r : draw_g->rows) draw_sum_oop += r.seats[0].combos;
  CHECK(std::abs(draw_sum_oop - table_total_reach) < 1e-3);

  // Filtered Range Explorer matches filtered HandClassTable totals!
  FilterSet f_ds = toggled_suit_class(FilterSet{}, PloSuitChip::kDs);
  const PloFilterText compiled_ds = plo_filter_text(f_ds, "plo4", est.plo_custom);
  CHECK(compiled_ds.error.empty());
  table_state.sync_node("sol_turn", node, &caps, gopt, compiled_ds.text, false);
  CHECK(table_state.run_sync(*sol) > 0);
  const double filt_table_reach = table_state.table().totals()->reach;
  CHECK(filt_table_reach > 0.0 && filt_table_reach < table_total_reach);

  const PloExplorerData edata_filt = query_plo_explorer(*sol, node, compiled_ds.text, est);
  PloExplorerInput ein_filt = ein;
  ein_filt.state = &f_ds;
  ein_filt.filtered = true;
  ein_filt.using_last_valid = true;
  const RangeExplorer rex_filt = plo_range_explorer(&node, edata_filt, ein_filt);
  CHECK(rex_filt.footer_line.find("last valid filter") != std::string::npos);
  double filt_made_sum = 0.0;
  for (const auto& g : rex_filt.groups)
    if (g.id == "made")
      for (const auto& r : g.rows) filt_made_sum += r.seats[0].combos;
  CHECK(std::abs(filt_made_sum - filt_table_reach) < 1e-3);

  // 3. DistributionGraph via `eqq:256` with filtered & hovered-row markers.
  const std::string hover_row_id = made_g->rows.front().id;
  const std::string hover_expr = plo_explorer_row_filter(hover_row_id, est.plo_custom, "plo4");
  CHECK(!hover_expr.empty());

  const PloGraphData gdata_base = query_plo_graph(*sol, node, "", hover_expr);
  GraphInput gin;
  gin.settings.equity = true;
  gin.settings.ev = true;
  const RangeGraph rg = plo_range_graph(&node, gdata_base, gin);
  CHECK(!rg.series.empty());
  CHECK(!rg.legend.empty());
  CHECK(rg.legend[0].tip.find("hands") != std::string::npos);
  bool saw_eq_series = false, saw_hover = false;
  for (const auto& s : rg.series) {
    CHECK(!s.line.empty());
    CHECK(!s.xs.empty() && s.xs.size() == s.ys.size());
    for (size_t i = 1; i < s.xs.size(); ++i) CHECK(s.xs[i] >= s.xs[i - 1] - 1e-9);
    if (!s.ev) {
      saw_eq_series = true;
      CHECK(s.mark_count > 0);
      if (s.hover_count > 0) {
        saw_hover = true;
        CHECK(!s.hover.empty());
      }
    }
  }
  CHECK(saw_eq_series);
  CHECK(saw_hover);

  // Filtered graph draws thin curve with filtered subset markers.
  const PloGraphData gdata_filt = query_plo_graph(*sol, node, compiled_ds.text, "");
  const RangeGraph rg_filt = plo_range_graph(&node, gdata_filt, gin);
  CHECK(!rg_filt.series.empty());
  CHECK(rg_filt.series[0].thin);
  CHECK(rg_filt.series[0].mark_count > 0);

  // 4. Copy Range & TSV/CSV export.
  bool rounded = false;
  const std::string copied = plo_node_copy_range(*sol, node, 0, compiled_ds.text, {}, &rounded);
  CHECK(!copied.empty());
  const api::HandRangeParse copied_parse = api::parse_hand_range("plo4", copied);
  CHECK(copied_parse.status.ok());
  CHECK(copied_parse.hands_matched > 0);

  const std::string copied_act = plo_node_copy_range(*sol, node, 0, "", {0}, &rounded);
  CHECK(!copied_act.empty());
  CHECK(api::parse_hand_range("plo4", copied_act).status.ok());

  CHECK(!plo_table_tsv(table_state, gopt).empty());
  CHECK(!plo_node_csv(table_state, NumberFormat{}).empty());
}

// ---- PL7d: PloRangeSheet painting, top2s partition, Class tree, Simplify, Undo/Redo -----------------------

TEST(app_pl7_range_sheet_painting_and_top2s) {
  // Mathematical invariant: all 169 `top2s` cell patterns parse, are pairwise disjoint, and partition all 270,725 PLO4 hands!
  std::vector<uint8_t> covered(270725, 0);
  uint64_t total_hands = 0;
  for (int cls = 0; cls < kNumClasses; ++cls) {
    const std::string pat = top2s_cell_pattern(cls, "plo4");
    const api::HandRangeParse rp = api::parse_hand_range("plo4", pat);
    CHECK(rp.status.ok());
    CHECK(rp.hands_matched > 0);
    total_hands += rp.hands_matched;
    for (size_t i = 0; i < rp.weights.size(); ++i) {
      if (rp.weights[i] > 0.0f) {
        CHECK_EQ(covered[i], uint8_t(0));
        covered[i] = 1;
      }
    }
  }
  CHECK_EQ(total_hands, uint64_t(270725));

  // Labels use "AK" in both halves (never hold'em "AKs").
  CHECK(top2s_cell_label(0) == "AA");
  CHECK(top2s_cell_label(1) == "AK");
  CHECK(top2s_cell_label(13) == "AK");
  CHECK(top2s_cell_tip(1) == "AK, top card suited");
  CHECK(top2s_cell_tip(13) == "AK, top card unsuited");

  // Paint 3 cells at 50% with `ds` suit-class chip active -> appends 3 PL2 terms -> evaluates via parse_hand_range.
  const std::vector<int32_t> board = *parse_board_text("Kh7d2c9s");
  PloRangeSheet sheet(0, "Range: OOP (BB)", "plo4", "", board, "25%", "IP (BTN)");
  sheet.set_brush(0.5f);
  sheet.toggle_suit_class(PloSuitChip::kDs);
  CHECK(sheet.press(0, false, false));   // AA
  CHECK(sheet.drag(1));                  // AK, top suited
  CHECK(sheet.drag(14));                 // KK
  CHECK(sheet.release());
  CHECK_EQ(sheet.term_count(), 3);
  CHECK(sheet.text_check().ok());
  CHECK(sheet.hands_matched() > 0);
  CHECK(std::abs(sheet.hands_weighted() - 0.5 * double(sheet.hands_matched())) < 1e-3);
  CHECK(sheet.live_hands() > 0 && sheet.live_hands() < sheet.hands_matched());
  CHECK(sheet.counts_readout().find("hands") != std::string::npos);
  CHECK(sheet.counts_readout().find("live on") != std::string::npos);

  const api::HandRangeParse painted_parse = api::parse_hand_range("plo4", sheet.text());
  CHECK(painted_parse.status.ok());
  CHECK_EQ(painted_parse.hands_matched, sheet.hands_matched());
  CHECK(sheet.grid_cells()[0].weight > 0.0f);  // AA cell has positive weight

  // Undo / Redo reverts and reapplies painting.
  const std::string after_paint = sheet.text();
  CHECK(sheet.can_undo() && sheet.undo());
  CHECK(sheet.text().empty() && sheet.hands_matched() == 0);
  CHECK(sheet.can_redo() && sheet.redo());
  CHECK(sheet.text() == after_paint);

  // Class tree view (Pairs > Suits): expand One pair and paint at 75%.
  CHECK(!sheet.class_rows().empty());
  const size_t base_rows = sheet.class_rows().size();
  int one_pair_idx = -1;
  for (size_t i = 0; i < sheet.class_rows().size(); ++i)
    if (sheet.class_rows()[i].label == "One pair") one_pair_idx = int(i);
  CHECK(one_pair_idx >= 0);
  CHECK(sheet.toggle_class_expand(one_pair_idx));
  CHECK(sheet.class_rows().size() > base_rows);
  CHECK(sheet.set_class_row_weight(one_pair_idx, 0.75f));
  CHECK(sheet.text().find("@75") != std::string::npos);
  CHECK(sheet.text_check().ok());

  // Simplify replaces text with normalized form and round-trips to identical weights.
  sheet.set_text("AA, KK:$ds");
  sheet.end_text();
  CHECK(sheet.can_simplify());
  const double before_w = sheet.hands_weighted();
  const uint64_t before_m = sheet.hands_matched();
  CHECK(sheet.simplify());
  CHECK(!sheet.can_simplify());
  CHECK(sheet.text() == sheet.normalized());
  CHECK_EQ(sheet.hands_matched(), before_m);
  CHECK(std::abs(sheet.hands_weighted() - before_w) < 1e-6);

  // Inline diagnostic error span & suit symbol normalization.
  sheet.set_text("AA**, AKs");
  CHECK(sheet.text_check().state == FieldState::kError);
  CHECK(sheet.error_span() == "AKs");
  CHECK(sheet.error_prefix() == "AA**, ");
  sheet.set_text("A♠K♠**");
  CHECK(sheet.converted_suits());
  CHECK(sheet.text() == "AsKs**");
  CHECK(sheet.text_check().ok());

  // Macro help table is populated.
  CHECK(!plo_macro_help().empty());
  CHECK(plo_range_syntax_help().find("$ds") != std::string::npos);
}

// ---- PL7d: Top-X% rankings, Store-as-weights threshold, Read-only node weights, TreeTabModel integration ---

TEST(app_pl7_range_sheet_rankings_weights_and_tree_tab) {
  const std::vector<int32_t> board = *parse_board_text("Kh7d2c9s");

  // 1. Top-X% ranking slider & picker using gs::api::rankings("plo4") + noise note.
  {
    PloRangeSheet s(0, "Range: OOP (BB)", "plo4", "15%", board);
    CHECK(s.ranking_available());
    CHECK(!s.rankings().empty());
    CHECK(s.ranking_noise_note().find("sampling noise") != std::string::npos);

    s.set_top_range(0.0, 20.0, false);
    CHECK(s.text() == "20%plo4_eq_v1");
    CHECK(s.text_check().ok());
    CHECK(s.hands_pct() > 19.0 && s.hands_pct() < 21.0);

    s.set_from_to_mode(true);
    s.set_top_range(5.0, 15.0, false);
    CHECK(s.text() == "5%-15%plo4_eq_v1");
    CHECK(s.text_check().ok());
    CHECK(s.hands_pct() > 9.0 && s.hands_pct() < 11.0);
  }

  // 2. Variant without ranking (PLO5) disables slider with exact reason.
  {
    PloRangeSheet s5(0, "Range: OOP (BB)", "plo5", "AA***", board);
    CHECK(!s5.ranking_available());
    CHECK(s5.ranking_disabled_reason() == "No hand ranking is available for this variant.");
  }

  // 3. Store-as-weights threshold (> 50 terms or > 2,000 chars) -> `iso_f32_b64` (65,728 B).
  {
    PloRangeSheet s(0, "Range: OOP (BB)", "plo4", "AA**", board);
    CHECK(!s.offer_store_as_weights());

    // Build 51 valid terms -> crosses term threshold (> 50).
    std::string many;
    for (int cls = 0; cls < 51; ++cls) {
      if (!many.empty()) many += ", ";
      many += top2s_cell_pattern(cls, "plo4");
    }
    s.set_text(many);
    s.end_text();
    CHECK_EQ(s.term_count(), 51);
    CHECK(s.offer_store_as_weights());
    const uint64_t matched_before = s.hands_matched();
    CHECK(s.store_as_weights());
    CHECK(s.stored_as_weights());
    CHECK(s.weights_notice() == "Custom weights over 16,432 classes · type to replace");

    // Decoded iso_f32_b64 is exactly 16,432 * 4 = 65,728 bytes and preserves matched hands count!
    const auto decoded = base64_decode(s.weights_b64());
    CHECK(decoded.has_value());
    CHECK_EQ(decoded->size(), size_t(16432 * 4));
    CHECK_EQ(s.hands_matched(), matched_before);

    // Typing replaces stored weights and returns to text mode.
    s.set_text("AA**:$ds");
    CHECK(!s.stored_as_weights());
    CHECK(s.weights_notice().empty());
    CHECK(s.text_check().ok());
  }

  // 4. Read-only notice for dense node-derived weights (`hands_u16_zstd_b64`).
  {
    const std::string dense = R"({"encoding":"hands_u16_zstd_b64","data":"AAAA"})";
    PloRangeSheet s(0, "Range: OOP (BB)", "plo4", dense, board);
    CHECK(s.read_only_node_weights());
    CHECK(s.weights_notice() == "Weights from a solved node; type a range to replace them.");
    // Painting is blocked while read-only node weights are active.
    CHECK(!s.press(0, false, false));
    // Typing replaces them cleanly.
    s.set_text("KK**:$ds");
    CHECK(!s.read_only_node_weights());
    CHECK(s.text_check().ok());
  }

  // 5. TreeTabModel integration: opens PloRangeSheet on PLO document, preserves user's typed text in document,
  //    while spot_key is computed from normalized form (D-10).
  {
    ManualPoster ui;
    WorkspaceEnv env;
    env.post_to_ui = ui.poster();
    Settings settings;
    const SpotDocument doc = *new_game_document(GameKind::kPloHeadsUpPostflop);
    Workspace ws(env, settings, doc);
    TreeTabModel m(ws, settings, ui.poster());

    CHECK(m.is_omaha());
    CHECK(m.open_sheet(0));
    CHECK(m.sheet() == nullptr);
    CHECK(m.plo_sheet() != nullptr);

    // Type non-normalized user spelling "AA:$ds, KK:$ds" and click OK.
    m.plo_sheet()->set_text("AA:$ds, KK:$ds");
    m.plo_sheet()->end_text();
    std::string err;
    CHECK(m.close_sheet(true, &err));
    CHECK(err.empty());
    CHECK(m.plo_sheet() == nullptr);

    // Document preserves the user's typed text!
    CHECK(m.field("range.oop").value == "AA:$ds, KK:$ds");
    const std::string spot_a = ws.document().doc().spot_json;
    const api::SpotCheck chk_a = api::check_spot(spot_a);
    CHECK(chk_a.status.ok());

    // Now write the normalized spelling "AA**:$ds,KK**:$ds" -> different stored text, IDENTICAL spot_key!
    CHECK(m.open_sheet(0));
    CHECK(m.plo_sheet()->simplify());
    CHECK(m.plo_sheet()->text() == "AA**:$ds,KK**:$ds");
    CHECK(m.close_sheet(true, &err));
    CHECK(m.field("range.oop").value == "AA**:$ds,KK**:$ds");
    const api::SpotCheck chk_b = api::check_spot(ws.document().doc().spot_json);
    CHECK(chk_b.status.ok());
    CHECK(chk_a.spot_key == chk_b.spot_key);
  }
}
