// C3' app core tests: U10 runouts, top-right boxes, card-picker colouring, runout strip, and line frequency
// overlay (gui.md §2.8, §6.3 U10; gui_contracts.md §4.3).
#include <cmath>
#include <string>
#include <vector>

#include "app/browser_model.hpp"
#include "app/cards.hpp"
#include "app/job_model.hpp"
#include "app/line_view.hpp"
#include "app/runouts_model.hpp"
#include "app/view_state.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
using gs::api::CardState;
using gs::api::NodeKind;
using gs::api::RunoutReport;

namespace {

std::unique_ptr<JobModel> stub_job() {
  auto job = std::make_unique<JobModel>("hu_postflop_stub");
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop_stub";
  const std::string spot = test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"));
  CHECK(job->build(spot, opts).ok());
  CHECK(test::wait_until(5.0, [&] {
    job->poll();
    return job->state() == gs::api::JobState::kReady;
  }));
  gs::api::Targets t;
  t.max_iterations = 10;
  CHECK(job->go(t).ok());
  CHECK(test::wait_until(5.0, [&] {
    job->poll();
    return job->state() == gs::api::JobState::kFinished;
  }));
  return job;
}

}  // namespace

TEST(app_runouts_template_and_line_freq_format) {
  // Flop decisions before any deal -> nullopt.
  CHECK(!runout_template_for("-", NodeKind::kDecision).has_value());
  CHECK(!runout_template_for("X/B18", NodeKind::kDecision).has_value());

  // At a chance node -> appends D*.
  const auto ch = runout_template_for("X/B18/C", NodeKind::kChance);
  CHECK(ch.has_value());
  CHECK(ch->template_path == "X/B18/C/D*");
  CHECK(ch->chance_path == "X/B18/C");
  CHECK_EQ(ch->current_card, -1);

  // At a turn decision -> replaces turn deal with D*.
  const auto turn = runout_template_for("X/B18/C/D8d/X", NodeKind::kDecision);
  CHECK(turn.has_value());
  CHECK(turn->template_path == "X/B18/C/D*/X");
  CHECK(turn->chance_path == "X/B18/C");
  const int c8d = *parse_card("8d");
  CHECK_EQ(turn->current_card, c8d);

  // On the river -> replaces innermost (river) deal with D*.
  const auto river = runout_template_for("X/X/D8d/X/X/D3c", NodeKind::kDecision);
  CHECK(river.has_value());
  CHECK(river->template_path == "X/X/D8d/X/X/D*");
  CHECK(river->chance_path == "X/X/D8d/X/X");
  const int c3c = *parse_card("3c");
  CHECK_EQ(river->current_card, c3c);

  // Line frequency formatting.
  CHECK(format_line_freq(-1.0).empty());
  CHECK(format_line_freq(0.0) == "0%");
  CHECK(format_line_freq(1.0) == "100%");
  CHECK(format_line_freq(0.5234) == "52.3%");
  CHECK(format_line_freq(0.0042) == "0.42%");
  CHECK(format_line_freq(0.00001) == "<0.01%");

  // ViewState round-trip for U10 flags (default omitted for backwards compatibility).
  ViewState v;
  CHECK(v.encode().find("lfo=") == std::string::npos);
  CHECK(v.encode().find("rstrip=") == std::string::npos);
  v.line_freq_overlay = true;
  v.runout_strip = true;
  const std::string enc = v.encode();
  CHECK(enc.find("lfo=1") != std::string::npos);
  CHECK(enc.find("rstrip=1") != std::string::npos);
  const ViewState dec = ViewState::decode(enc);
  CHECK(dec.line_freq_overlay);
  CHECK(dec.runout_strip);
}

TEST(app_runouts_combo_vs_frequencies_exact) {
  const gs::api::NavResult nav = test::load_nav("nav_root");
  const ActionPalette pal = ActionPalette::for_theme(UiTheme::kLight);
  NumberFormat fmt;

  // No selection -> hint.
  const auto none = combo_vs_frequencies(nav.node, -1, -1, fmt, pal, BandOrder::kAggressiveFirst);
  CHECK(!none.has_data);

  // Exact combo AsKs: verify against independent brute-force inclusion-exclusion over all 1326 combos.
  const int as = *parse_card("As"), ks = *parse_card("Ks");
  const int ask_idx = combo_index(ks, as);
  const auto vs_exact = combo_vs_frequencies(nav.node, -1, ask_idx, fmt, pal, BandOrder::kAggressiveFirst);
  CHECK(vs_exact.has_data);
  CHECK(vs_exact.subtitle == "vs A♠K♠");
  CHECK_EQ(vs_exact.rows.size(), nav.node.header.actions.size());

  const CardMask om = combo_mask(ask_idx);
  const int actor = nav.node.header.actor;
  const int n_act = int(nav.node.header.actions.size());
  std::vector<double> act_mass(size_t(n_act), 0.0);
  double total_mass = 0.0;
  for (int c = 0; c < gs::api::kNumCombos; ++c) {
    const size_t idx = size_t(actor) * gs::api::kNumCombos + size_t(c);
    if (!nav.node.present[idx] || (combo_mask(c) & om) != 0) continue;
    const double r = nav.node.reach[idx];
    total_mass += r;
    for (int a = 0; a < n_act; ++a) act_mass[size_t(a)] += r * nav.node.strategy[size_t(a) * gs::api::kNumCombos + size_t(c)];
  }
  const auto perm = band_permutation(nav.node.header.actions, BandOrder::kAggressiveFirst);
  double freq_sum = 0.0;
  for (size_t i = 0; i < perm.size(); ++i) {
    const double expected = act_mass[size_t(perm[i])] / total_mass;
    CHECK(std::fabs(vs_exact.rows[i].freq - expected) < 1e-6);
    freq_sum += vs_exact.rows[i].freq;
  }
  CHECK(std::fabs(freq_sum - 1.0) < 1e-6);

  // Board-blocked combo (QsJh on QsJh2h) -> blocked note.
  const int qs = *parse_card("Qs"), jh = *parse_card("Jh");
  const auto blocked = combo_vs_frequencies(nav.node, -1, combo_index(jh, qs), fmt, pal, BandOrder::kAggressiveFirst);
  CHECK(!blocked.has_data);

  // Hand class (AKs = class 1): valid frequencies summing to 1.
  const auto vs_cls = combo_vs_frequencies(nav.node, 1, -1, fmt, pal, BandOrder::kAggressiveFirst);
  CHECK(vs_cls.has_data);
  CHECK(vs_cls.subtitle == "vs AKs");
  double cls_sum = 0;
  for (const auto& r : vs_cls.rows) cls_sum += r.freq;
  CHECK(std::fabs(cls_sum - 1.0) < 1e-6);
}

TEST(app_runouts_grid_table_filters_picker_and_strip) {
  auto job = stub_job();
  const SolutionRef sol = job->solution();
  CHECK(sol != nullptr);
  CHECK(sol->capabilities().runouts);

  gs::api::RunoutQuery q;
  q.path_template = "X/B18/C/D*/X";
  q.fields = gs::api::kStrategy | gs::api::kValues | gs::api::kEquity;
  const RunoutReport rep = sol->runouts(q);
  CHECK(rep.status.ok());
  CHECK_EQ(rep.rows.size(), size_t(52));

  NumberFormat fmt;
  const auto choices = runout_metric_choices(rep, fmt, BandOrder::kAggressiveFirst);
  CHECK(choices.size() >= 7);  // Strategy + actions + 3 metrics x 2 seats
  CHECK(choices[0].kind == RunoutMetricKind::kStrategy);

  // Board of S3_QsJh2h: Qs, Jh, 2h.
  const std::vector<int32_t> board = {*parse_card("Qs"), *parse_card("Jh"), *parse_card("2h")};

  // Strategy grid: verify Pio 13x4 orientation (col = rank 2..A, row = suit ♣ ♦ ♥ ♠).
  RunoutGridOptions opts;
  opts.metric = choices[0];
  opts.board = board;
  opts.current_card = *parse_card("8d");
  opts.pot = 91;
  opts.format = fmt;
  opts.palette = ActionPalette::for_theme(UiTheme::kLight);
  opts.band_order = BandOrder::kAggressiveFirst;

  const RunoutGridModel strat_grid = build_runout_grid(rep, opts);
  CHECK(strat_grid.is_strategy);
  CHECK_EQ(strat_grid.cells.size(), size_t(52));
  CHECK_EQ(strat_grid.available_count, 49);
  CHECK_EQ(strat_grid.matched_count, 49);
  // 2c is col 0, row 0; As is col 12, row 3.
  CHECK_EQ(strat_grid.cells[0].col, 0);
  CHECK_EQ(strat_grid.cells[0].row, 0);
  CHECK_EQ(strat_grid.cells[51].col, 12);
  CHECK_EQ(strat_grid.cells[51].row, 3);
  CHECK(!strat_grid.cells[size_t(*parse_card("Qs"))].available);
  CHECK(strat_grid.cells[size_t(*parse_card("8d"))].current);
  CHECK(strat_grid.cells[size_t(*parse_card("8d"))].isomorphic);
  CHECK(!strat_grid.cells[size_t(*parse_card("8d"))].bands.empty());

  // Scalar metric (EV OOP): heat colors, legend, shortlist, and exact average match.
  auto ev0_it = std::find_if(choices.begin(), choices.end(),
                             [](const RunoutMetricChoice& m) { return m.id == "ev:0"; });
  CHECK(ev0_it != choices.end());
  opts.metric = *ev0_it;
  const RunoutGridModel ev_grid = build_runout_grid(rep, opts);
  CHECK(!ev_grid.is_strategy);
  CHECK(ev_grid.show_legend);
  CHECK(ev_grid.average.has_value);
  CHECK(std::fabs(ev_grid.average.value - rep.average.seat_ev[0]) < 1e-6);
  CHECK_EQ(ev_grid.highest.size(), size_t(5));
  CHECK_EQ(ev_grid.lowest.size(), size_t(5));
  CHECK(ev_grid.highest.front().value >= ev_grid.highest.back().value);
  CHECK(ev_grid.lowest.front().value <= ev_grid.lowest.back().value);
  CHECK(ev_grid.highest.front().value >= ev_grid.lowest.front().value);

  // Filters: Pairs board (Q, J, 2 -> 3 cards each of remaining 3 suits = 9 cards).
  opts.filter.required_tags = kTagPairsBoard;
  const RunoutGridModel paired_grid = build_runout_grid(rep, opts);
  CHECK_EQ(paired_grid.matched_count, 9);
  CHECK(paired_grid.cells[size_t(*parse_card("Qc"))].matched);
  CHECK(!paired_grid.cells[size_t(*parse_card("Ac"))].matched);

  // Flush card on QsJh2h: hearts appear twice -> 11 remaining hearts match kTagFlushCard.
  opts.filter.required_tags = kTagFlushCard;
  const RunoutGridModel flush_grid = build_runout_grid(rep, opts);
  CHECK_EQ(flush_grid.matched_count, 11);
  CHECK(flush_grid.cells[size_t(*parse_card("Ah"))].matched);
  CHECK(!flush_grid.cells[size_t(*parse_card("As"))].matched);

  // Overcard on QsJh2h: Kings and Aces (8 cards).
  opts.filter.required_tags = kTagOvercard;
  const RunoutGridModel over_grid = build_runout_grid(rep, opts);
  CHECK_EQ(over_grid.matched_count, 8);

  // Text filter ("A K"): 8 cards.
  opts.filter = {};
  opts.filter.text = "A K";
  const RunoutGridModel text_grid = build_runout_grid(rep, opts);
  CHECK_EQ(text_grid.matched_count, 8);

  // Sortable table: pinned Average at row 0, sorting changes card order while Average stays row 0.
  opts.filter = {};
  const RunoutTableModel tbl_desc = build_runout_table(rep, opts, 2, true);
  const RunoutTableModel tbl_asc = build_runout_table(rep, opts, 2, false);
  CHECK_EQ(tbl_desc.rows.size(), size_t(50));  // 1 pinned Average + 49 available cards
  CHECK(tbl_desc.rows[0].is_average);
  CHECK(tbl_asc.rows[0].is_average);
  CHECK(tbl_desc.rows[1].sort_keys[2] >= tbl_desc.rows.back().sort_keys[2]);
  CHECK(tbl_asc.rows[1].sort_keys[2] <= tbl_asc.rows.back().sort_keys[2]);
  const std::string tsv = tbl_desc.to_tsv();
  CHECK(tsv.find("Card\tWeight") == 0);
  CHECK(tsv.find("Average\t") != std::string::npos);

  // Card-picker colouring: active for scalar metric, inactive for Strategy.
  const PickerMetricData pm = build_picker_metrics(rep, opts);
  CHECK(pm.active);
  CHECK_EQ(pm.colors.size(), size_t(52));
  CHECK(!pm.values[size_t(*parse_card("8d"))].empty());
  CHECK(pm.suffixes[size_t(*parse_card("8d"))].find("EV OOP") != std::string::npos);
  CHECK(pm.values[size_t(*parse_card("Qs"))].empty());

  // Runout Strip: sorted by card vs sorted by value.
  const RunoutStripModel strip_rank = build_runout_strip(rep, opts, false);
  const RunoutStripModel strip_val = build_runout_strip(rep, opts, true);
  CHECK(strip_rank.has_data);
  CHECK_EQ(strip_rank.cards.size(), size_t(49));
  CHECK(strip_rank.cards.front().card > strip_rank.cards.back().card);
  CHECK(strip_val.cards.front().value >= strip_val.cards.back().value);

  // Top-right Box 2: average action frequencies across runouts.
  const FreqBoxModel box2 = runout_avg_frequencies(rep, fmt, opts.palette, BandOrder::kAggressiveFirst);
  CHECK(box2.has_data);
  CHECK_EQ(box2.rows.size(), rep.actions.size());
  double avg_sum = 0;
  for (const auto& r : box2.rows) avg_sum += r.freq;
  CHECK(std::fabs(avg_sum - 1.0) < 1e-6);
}

TEST(app_runouts_async_model_caching_and_line_freq_browser) {
  auto job = stub_job();
  const SolutionRef sol = job->solution();
  ManualPoster poster;
  RunoutsModel rm(poster.poster());

  rm.request(sol, "X/B18/C/D*/X", gs::api::kStrategy | gs::api::kValues, /*cache_key=*/1);
  CHECK(rm.loading());
  CHECK_EQ(rm.queries_sent(), uint64_t(1));
  CHECK(test::wait_until(5.0, [&] {
    poster.drain();
    return !rm.loading();
  }));
  CHECK(rm.report() != nullptr);
  CHECK(rm.report()->status.ok());

  // Same template, cache key, subset of fields -> instant cache hit (no extra query!).
  rm.request(sol, "X/B18/C/D*/X", gs::api::kStrategy, /*cache_key=*/1);
  CHECK(!rm.loading());
  CHECK_EQ(rm.queries_sent(), uint64_t(1));

  // Requesting an additional field (kEquity) triggers a query merging fields.
  rm.request(sol, "X/B18/C/D*/X", gs::api::kEquity, /*cache_key=*/1);
  CHECK(rm.loading());
  CHECK_EQ(rm.queries_sent(), uint64_t(2));
  CHECK(test::wait_until(5.0, [&] {
    poster.drain();
    return !rm.loading();
  }));
  CHECK((rm.report_fields() & gs::api::kEquity) != 0);
  CHECK(!rm.report()->average.seat_equity.empty());

  // BrowserModel with ViewState::line_freq_overlay requests kLineFreq and populates LineBox::line_freq_text.
  BrowserModel bm(poster.poster());
  bm.set_source(sol, "X/B18/C/D8d");
  CHECK(test::wait_until(5.0, [&] {
    poster.drain();
    return !bm.loading() && bm.snapshot() != nullptr;
  }));
  CHECK((bm.snapshot()->fields & gs::api::kLineFreq) == 0);
  CHECK(bm.line_boxes().front().line_freq_text.empty());

  ViewState v = bm.view();
  v.line_freq_overlay = true;
  bm.set_view(v);
  CHECK(test::wait_until(5.0, [&] {
    poster.drain();
    return !bm.loading() && (bm.snapshot()->fields & gs::api::kLineFreq) != 0;
  }));
  const auto boxes = bm.line_boxes();
  CHECK(!boxes.empty());
  CHECK(boxes[0].line_freq_text == "100%");
  CHECK(boxes.back().line_freq >= 0.0 && boxes.back().line_freq <= 1.0);
  CHECK(!boxes.back().line_freq_text.empty());
}

TEST(app_runouts_destroy_while_busy) {
  auto job = stub_job();
  const SolutionRef sol = job->solution();
  ManualPoster poster;
  {
    RunoutsModel rm(poster.poster());
    rm.request(sol, "X/B18/C/D*/X", gs::api::kStrategy | gs::api::kValues | gs::api::kEquity, 1);
  }
  // Draining posted callbacks after destruction must be a safe no-op.
  poster.drain();
  CHECK(true);
}
