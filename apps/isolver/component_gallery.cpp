// isolver-components: the C10' component gallery and the components' input-path tests (S1 components,
// docs/design/gui_s1_components.md).
//
//   isolver-components --gallery DIR        render every gallery page offscreen (Slint's software renderer
//                                           on a headless platform: no window), one PNG per page and theme into DIR
//   isolver-components --window S [DIR]    show the gallery in a real window, flip through the pages in S
//                                           seconds (snapshots into DIR when given), then quit
//   isolver-components --test              drive ComponentTestbed through the real input path (pointer and
//                                           key events dispatched to the window: hit-testing, TouchArea,
//                                           FocusScope) into the adapters and the C3' logic; exit 1 on failure
//   isolver-components --gridbench S [--scale F] [--max-ms MS]
//                                           GridBench (gui.md §3.10): the strategy grid alone in a real window,
//                                           every cell and band changed each frame for S seconds; reports the
//                                           update, render (CPU) and offscreen full-redraw times; exit 1 when
//                                           --max-ms is given and the full-redraw p95 exceeds it
//
// Data: the C7 fixtures (tests/fixtures/api) and gs::app::sample_node() for what they lack (8 actions,
// blocked classes, an empty range). Headless runs need no display, so the tests run in CI without Xvfb.
#include <slint-platform.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "app/cards.hpp"
#include "app/grid_model.hpp"
#include "app/key_cards.hpp"
#include "app/line_view.hpp"
#include "app/pk_cards.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/pk_line.hpp"
#include "app/pk_range.hpp"
#include "app/pk_samples.hpp"
#include "component_adapters.hpp"
#include "fixtures.hpp"
#include "frame_probe.hpp"
#include "png.hpp"

namespace {

namespace api = gs::api;
namespace app = gs::app;
using namespace isolver::pk;

// ---- Headless platform: Slint's software renderer, no window system -------------------------------------------

class HeadlessWindow : public slint::platform::WindowAdapter {
 public:
  slint::platform::SoftwareRenderer renderer_{slint::platform::SoftwareRenderer::RepaintBufferType::NewBuffer};
  slint::PhysicalSize size_{slint::Size<uint32_t>{1280, 860}};
  slint::PhysicalSize size() override { return size_; }
  void set_size(slint::PhysicalSize s) override {
    size_ = s;
    window().dispatch_resize_event(slint::LogicalSize(slint::Size<float>{float(s.width), float(s.height)}));
  }
  slint::platform::AbstractRenderer& renderer() override { return renderer_; }
  void set_visible(bool v) override {
    if (v) window().dispatch_resize_event(slint::LogicalSize(slint::Size<float>{float(size_.width), float(size_.height)}));
  }
  void request_redraw() override {}
  // RGBA8 of the whole window.
  std::vector<uint8_t> render_rgba() {
    slint::platform::update_timers_and_animations();
    std::vector<slint::Rgb8Pixel> buf(size_t(size_.width) * size_.height);
    renderer_.render(std::span<slint::Rgb8Pixel>(buf.data(), buf.size()), size_.width);
    std::vector<uint8_t> out(buf.size() * 4);
    for (size_t i = 0; i < buf.size(); ++i) {
      out[4 * i] = buf[i].r;
      out[4 * i + 1] = buf[i].g;
      out[4 * i + 2] = buf[i].b;
      out[4 * i + 3] = 255;
    }
    return out;
  }
};

class HeadlessPlatform : public slint::platform::Platform {
 public:
  HeadlessWindow* last = nullptr;
  std::unique_ptr<slint::platform::WindowAdapter> create_window_adapter() override {
    auto w = std::make_unique<HeadlessWindow>();
    last = w.get();
    return w;
  }
};

HeadlessPlatform* install_headless() {
  auto p = std::make_unique<HeadlessPlatform>();
  HeadlessPlatform* raw = p.get();
  slint::platform::set_platform(std::move(p));
  return raw;
}

// ---- Data ---------------------------------------------------------------------------------------------------

api::ChanceView load_chance(const std::string& name) {
  const auto d = nlohmann::json::parse(app::test::read_text(app::test::source_path("tests/fixtures/api/" + name + ".json")));
  api::ChanceView v;
  v.path = d.at("path");
  for (const auto& c : d.at("cards")) {
    api::CardOutcome o;
    o.card = c.at("card");
    const std::string s = c.at("state");
    o.state = s == "dealt" ? api::CardState::kDealt : s == "isomorphic" ? api::CardState::kIsomorphic : api::CardState::kDead;
    o.representative = c.at("representative");
    v.cards.push_back(o);
  }
  return v;
}

int card(const char* s) { return *app::parse_card(s); }

struct Data {
  api::NavResult root = app::test::load_nav("nav_root");
  api::NavResult facing = app::test::load_nav("nav_X_B18");
  api::NavResult turn = app::test::load_nav("nav_X_B18_C_D8d");
  api::ChanceView chance = load_chance("chance_X_B18_C");
  std::vector<int32_t> flop{card("Qs"), card("Jh"), card("2h")};
};

// The line view's boxes of a navigation (the app core's one line model, as BrowserModel::line_boxes()).
std::vector<app::LineBox> line_of(const api::NavResult& nav) {
  app::LineOptions o;
  o.seats = nav.node.seats;
  o.resolved_path = nav.node.resolved_path;
  return app::build_line(nav.line, o);
}

api::NodeView eight_actions(const std::vector<int32_t>& board, bool values = true) {
  app::SampleNodeOptions o;
  o.actions = 8;
  o.with_values = values;
  return app::sample_node(board, o);
}

// ---- Gallery ------------------------------------------------------------------------------------------------

template <class T>
std::shared_ptr<slint::VectorModel<T>> model(std::vector<T> v = {}) {
  return std::make_shared<slint::VectorModel<T>>(std::move(v));
}

GridSample grid_sample(const std::string& title, const app::GridModel& g, const app::FilterView& f = {},
                       const std::vector<int>& selected = {}, int pinned = -1, int focus = -1,
                       const app::HeatLegend* legend = nullptr) {
  StrategyGridFeed feed;
  feed.apply(g, f);
  feed.set_selection(selected);
  GridSample s{};
  s.title = str(title);
  s.cells = feed.cells;
  s.bands = feed.bands;
  s.descriptions = feed.descriptions;
  s.selected = feed.selected;
  s.pinned = pinned;
  s.focus = focus;
  HeatLegendFeed lf;
  if (legend) lf.apply(*legend);
  s.stops = lf.stops;
  s.low = str(lf.low);
  s.mid = str(lf.mid);
  s.high = str(lf.high);
  s.legend = str(lf.description);
  s.columns = g.columns;
  s.row_labels = feed.row_labels;
  s.col_labels = feed.col_labels;
  return s;
}

GridSample value_sample(const std::string& title, const api::NodeView& n, app::GridOptions o) {
  const app::GridModel g = app::build_grid(n, o);
  const app::HeatLegend l =
      app::heat_legend(app::value_scale(n, o), o.mode, o.format, double(n.header.pot));
  return grid_sample(title, g, {}, {}, -1, -1, &l);
}

RangeSample range_sample(const std::string& title, const std::vector<float>& w, app::CardMask board, int focus = -1,
                         bool show_weights = false) {
  RangeGridFeed f;
  f.apply(w, board);
  const app::Rgb fill = *app::Rgb::from_hex("#D6A84A");
  RangeSample s{};
  s.title = str(title);
  s.weights = f.weights;
  s.labels = f.labels;
  s.blocked = f.blocked;
  s.texts = f.texts;
  s.descriptions = f.descriptions;
  s.fill = color(fill);
  s.fill_text = fill_text_color(fill);
  s.caption = str(f.caption);
  s.focus = focus;
  s.show_weights = show_weights;
  return s;
}

SummarySample summary_sample(const std::string& title, const app::GridModel& g, const app::ActionFilter& filter) {
  ActionSummaryFeed f;
  f.apply(g, app::filter_view(g, filter), filter);
  SummarySample s{};
  s.title = str(title);
  s.actions = f.actions;
  s.mix = f.mix;
  s.selected = f.selected;
  s.states = f.chip_states;
  s.descriptions = f.descriptions;
  return s;
}

ComboSample combo_sample(const std::string& title, const api::NodeView& n, int seat, int cls, app::ComboSort sort,
                         bool desc, bool frozen) {
  app::ComboTableOptions o;
  o.sort = sort;
  o.descending = desc;
  const app::ComboTable t = app::combo_table(n, seat, cls, o);
  ComboDetailFeed f;
  f.apply(t, sort, desc);
  ComboSample s{};
  s.title = str(title);
  s.name = str(t.title);
  s.caption = str(t.caption);
  s.rows = f.rows;
  s.columns = f.columns;
  s.matrix = f.matrix;
  s.mrows = f.matrix_rows;
  s.mcols = f.matrix_columns;
  s.class_row = f.class_row;
  s.statuses = f.statuses;
  s.descriptions = f.descriptions;
  s.frozen = frozen;
  s.sort_column = f.sort_column;
  s.sort_descending = desc;
  return s;
}

PickerSample picker_sample(const std::string& title, const std::vector<app::PickerCard>& cards, bool four, int focus) {
  CardPickerFeed f;
  f.apply(cards, four);
  PickerSample s{};
  s.title = str(title);
  s.cards = f.cards;
  s.descriptions = f.descriptions;
  s.suit_colors = f.suit_colors;
  s.focus = focus;
  return s;
}

BoardSample board_sample(const std::string& title, const std::vector<int32_t>& board, int slots, bool four, int highlighted) {
  BoardFeed f;
  f.apply(board, slots, four);
  BoardSample s{};
  s.title = str(title);
  s.slots = f.slots;
  s.descriptions = f.descriptions;
  s.suit_colors = f.suit_colors;
  s.highlighted = highlighted;
  return s;
}

std::vector<float> reach_row(const api::NodeView& n, int seat) {
  const float* r = app::hand_row(n.reach, seat);
  return r ? std::vector<float>(r, r + app::kNumCombos) : std::vector<float>(size_t(app::kNumCombos), 0.0f);
}

void fill_gallery(Gallery& g, const Data& d) {
  const api::NodeView& root = d.root.node;
  const app::CardMask flop = app::board_mask(d.flop);

  // Page 0 (the S0 overview), from the fixtures.
  {
    StrategyGridFeed strat, heat;
    app::GridOptions o;
    const app::GridModel sg = app::build_grid(root, o);
    strat.apply(sg);
    o.mode = app::ViewMode::kEv;
    heat.apply(app::build_grid(root, o));
    ActionSummaryFeed sum;
    sum.apply(sg, {}, {});
    g.set_cells(strat.cells);
    g.set_bands(strat.bands);
    g.set_heat_cells(heat.cells);
    g.set_actions(sum.actions);
    g.set_mix_bands(sum.mix);
    HeatLegendFeed lf;
    lf.apply(app::heat_legend(app::value_scale(root, o), o.mode, o.format, double(root.header.pot)));
    g.set_heat_stops(lf.stops);
    RangeGridFeed rf;
    rf.apply(reach_row(root, 1), flop);
    g.set_range_weights(rf.weights);
    g.set_class_labels(rf.labels);
    CardPickerFeed cf;
    cf.apply(app::picker_cards(d.chance, card("8d")), false);
    g.set_cards(cf.cards);
    BoardFeed bf;
    bf.apply(d.flop, 5, false);
    g.set_board(bf.slots);
    ComboDetailFeed df;
    df.apply(app::combo_table(root, root.header.actor, app::class_at(0, 1), {}), app::ComboSort::kEv, true);
    g.set_combo_rows(df.rows);
    g.set_combo_columns(df.columns);
  }

  // Page 1: strategy grids.
  {
    std::vector<GridSample> v;
    app::GridOptions o;
    const app::GridModel typical = app::build_grid(root, o);
    v.push_back(grid_sample("Typical: flop root, OOP to act (fill = weight)", typical));
    const app::ActionFilter bet{1};
    v.push_back(grid_sample("Hover, pin AKs, ⇧-select, focus KQs, filter to Bet 18", typical,
                            app::filter_view(typical, bet), {app::class_at(0, 2), app::class_at(0, 3), app::class_at(1, 3)},
                            app::class_at(0, 1), app::class_at(1, 2)));
    app::GridOptions full;
    full.fill_by_weight = false;
    const api::NodeView eight = eight_actions(d.flop);
    v.push_back(grid_sample("8 actions, classic palette (full cell)", app::build_grid(eight, full)));
    app::GridOptions cb = full;
    cb.palette.preset = app::PalettePreset::kColourBlind;
    v.push_back(grid_sample("8 actions, colour-blind palette (Okabe-Ito)", app::build_grid(eight, cb)));
    app::SampleNodeOptions empty;
    empty.range_share = 0;
    v.push_back(grid_sample("All zero: an empty range", app::build_grid(app::sample_node(d.flop, empty), o)));
    v.push_back(grid_sample("No node", app::GridModel{}));
    g.set_grid_samples(model(v));
  }

  // Page 2: value maps.
  {
    std::vector<GridSample> v;
    app::GridOptions o;
    o.mode = app::ViewMode::kEv;
    v.push_back(value_sample("EV (diverging around the range EV)", d.facing.node, o));
    o.mode = app::ViewMode::kEquity;
    v.push_back(value_sample("Equity (diverging around 50%)", d.facing.node, o));
    o.mode = app::ViewMode::kRange;
    o.seat = 1;
    v.push_back(value_sample("Range, IP (sequential 0..1)", root, o));
    app::GridOptions sev;
    sev.mode = app::ViewMode::kStrategyEv;
    sev.format.units = app::Units::kPotPercent;
    v.push_back(grid_sample("Strategy+EV, EV in % pot", app::build_grid(d.turn.node, sev)));
    const std::vector<int32_t> aces{card("Ac"), card("Ad"), card("Ah"), card("Ks"), card("2c")};
    v.push_back(grid_sample("Board A♣ A♦ A♥ K♠ 2♣: AA hatched", app::build_grid(app::sample_node(aces, {}), {})));
    app::GridOptions ip;
    ip.seat = 1;
    v.push_back(grid_sample("Strategy mode, seat not to act (IP): range only", app::build_grid(root, ip)));
    g.set_value_samples(model(v));
  }

  // Page 3: range grids.
  {
    std::vector<RangeSample> v;
    v.push_back(range_sample("Empty range", std::vector<float>(size_t(app::kNumCombos), 0.0f), 0));
    v.push_back(range_sample("IP range at the root (editable; hover)", reach_row(root, 1), flop));
    std::vector<float> w(size_t(app::kNumCombos), 1.0f);
    for (int k = 0; k < app::kNumClasses; ++k)
      if (k % 7 == 3) app::paint_class(w, k, 0.5f, 0);
      else if (k % 11 == 5) app::paint_class(w, k, 0.25f, 0);
    v.push_back(range_sample("Full range, partial weights, keyboard focus, weights shown", w, 0, app::class_at(1, 0), true));
    const std::vector<int32_t> aces{card("Ac"), card("Ad"), card("Ah")};
    std::vector<float> top(size_t(app::kNumCombos), 0.0f);
    for (int k = 0; k < app::kNumClasses; ++k)
      if (k / 13 + k % 13 < 8) app::paint_class(top, k, 1.0f, app::board_mask(aces));
    v.push_back(range_sample("Board A♣ A♦ A♥: AA blocked", top, app::board_mask(aces)));
    g.set_range_samples(model(v));
    g.set_brush_weight(0.5f);
    g.set_brush_text("50%");
  }

  // Page 4: cards.
  {
    std::vector<PickerSample> p;
    p.push_back(picker_sample("Turn after X, B18, C: 8♦ current, ~ isomorphic, 3 dead (hover 2♦)",
                              app::picker_cards(d.chance, card("8d")), false, -1));
    const int sel[] = {card("Qs"), card("Jh"), card("2h")};
    p.push_back(picker_sample("Board picker, four-colour deck, 2♣ dead, focus 9♥",
                              app::picker_cards(app::CardMask{1} << card("2c"), sel), true, card("9h")));
    g.set_picker_samples(model(p));
    std::vector<BoardSample> b;
    b.push_back(board_sample("Empty board (5 slots)", {}, 5, false, -1));
    b.push_back(board_sample("Flop Q♠ J♥ 2♥", d.flop, 5, false, -1));
    b.push_back(board_sample("Turn 8♦, river slot highlighted (four-colour)", d.turn.node.header.board, 5, true, 4));
    b.push_back(board_sample("Flop picker (3 slots), slot 2 highlighted", {card("As"), card("Kd")}, 3, false, 2));
    g.set_board_samples(model(b));
  }

  // Page 5: action summaries.
  {
    std::vector<SummarySample> v;
    const app::GridModel typical = app::build_grid(root, {});
    v.push_back(summary_sample("Typical: flop root", typical, {}));
    v.push_back(summary_sample("Click Bet 18: filter (Check dimmed)", typical, {1}));
    const app::GridModel eight = app::build_grid(eight_actions(d.flop), {});
    v.push_back(summary_sample("8 actions, ⌘-click filter to two", eight, {2, 5}));
    app::SampleNodeOptions empty;
    empty.range_share = 0;
    v.push_back(summary_sample("All zero: an empty range", app::build_grid(app::sample_node(d.flop, empty), {}), {}));
    g.set_summary_samples(model(v));
  }

  // Page 6: combo detail.
  {
    std::vector<ComboSample> v;
    const int actor = root.header.actor;
    v.push_back(combo_sample("Empty (nothing hovered)", root, actor, -1, app::ComboSort::kEv, true, false));
    v.push_back(combo_sample("AJs: suited (diagonal), J♥ on the board blocks one, sorted by EV", root, actor,
                             app::class_at(0, 3), app::ComboSort::kEv, true, false));
    v.push_back(combo_sample("22: pair, 2♥ on the board blocks 3, combo order; frozen (⌥)", root, actor,
                             app::class_at(12, 12), app::ComboSort::kCombo, false, true));
    v.push_back(combo_sample("AKo: 8 actions, 12 offsuit combos, no values yet, sorted by weight",
                             eight_actions(d.flop, false), 0, app::class_at(1, 0), app::ComboSort::kWeight, true, false));
    g.set_combo_samples(model(v));
  }

  // Page 7: line and sparkline.
  {
    LineFeed lf;
    const auto boxes = line_of(d.turn);
    lf.apply(boxes, false);
    g.set_line_boxes(lf.boxes);
    std::vector<app::LineBox> long_line = boxes;
    for (auto& b : long_line) b.current = false;
    long_line.insert(long_line.end(), boxes.begin(), boxes.end());
    LineFeed ll;
    ll.apply(long_line, false);
    g.set_line_boxes_long(ll.boxes);
    const double target = 0.3;
    const app::SparklinePath sp =
        app::sparkline_path({0, 1, 2, 3, 4, 5}, {4.1, 2.5, 1.9, 1.5, 0.9, 0.5}, true, &target, 260.0 / 54.0);
    g.set_spark_commands(str(sp.commands));
    g.set_spark_view_width(float(sp.view_width));
    g.set_spark_last_x(float(sp.last_x));
    g.set_spark_last_y(float(sp.last_y));
    g.set_spark_target_y(float(sp.target_y));
    g.set_spark_description(str(sp.description));
  }
  // ---- Page 8: PLO hand views (plo_ui.md §9.2) ----
  {
    const auto& vb = g.global<ViewsBridge>();
    vb.set_has_source(true);
    vb.set_is_omaha(true);
    vb.set_plo_show_ev(true);
    vb.set_plo_show_eq(true);
    vb.set_plo_show_bucket(true);
    vb.set_node_ev_header(str("EV"));
    vb.set_plo_sort_key(str("reach"));
    vb.set_plo_sort_descending(true);

    std::vector<PloActionColData> acols;
    auto mk_ac = [&](const char* lbl, const char* slbl, uint8_t r, uint8_t gr, uint8_t bl, int act) {
      PloActionColData a{};
      a.label = str(lbl);
      a.short_label = str(slbl);
      a.color = slint::Color::from_rgb_uint8(r, gr, bl);
      a.ink = slint::Color::from_rgb_uint8(0xFF, 0xFF, 0xFF);
      a.action = act;
      return a;
    };
    acols.push_back(mk_ac("Check", "Chk", 0x4A, 0x8B, 0x5C, 0));
    acols.push_back(mk_ac("Bet 15", "B15", 0xC8, 0x5A, 0x4A, 1));
    acols.push_back(mk_ac("Bet 20", "B20", 0x8C, 0x35, 0x2A, 2));
    vb.set_plo_action_cols(std::make_shared<slint::VectorModel<PloActionColData>>(acols));

    auto mk_row = [&](int depth, bool loaded, bool exp, bool expanded, bool sel, const char* lbl, const char* pct,
                      const char* hnd, const char* f0, const char* f1, const char* f2, const char* ev, const char* eq,
                      const char* bkt) {
      PloTableRowData r{};
      r.depth = depth;
      r.loaded = loaded;
      r.expandable = exp;
      r.expanded = expanded;
      r.selected = sel;
      r.label = str(lbl);
      r.range_pct = str(pct);
      r.hands_text = str(hnd);
      r.af0 = str(f0);
      r.af1 = str(f1);
      r.af2 = str(f2);
      r.ev_text = str(ev);
      r.eq_text = str(eq);
      r.bucket_text = str(bkt);
      r.description = str(lbl);
      r.band_count = loaded ? 3 : 0;
      r.b0_x0 = 0.0f; r.b0_x1 = 0.25f; r.b0_color = acols[0].color;
      r.b1_x0 = 0.25f; r.b1_x1 = 0.60f; r.b1_color = acols[1].color;
      r.b2_x0 = 0.60f; r.b2_x1 = 1.00f; r.b2_color = acols[2].color;
      return r;
    };
    std::vector<PloTableRowData> rows = {
        mk_row(0, true, true, true, false, "Top set", "1.9%", "412", "12", "30", "58", "~31.4", "88%", "—"),
        mk_row(1, true, true, true, true, "Nut flush draw", "0.6%", "130", "2", "10", "88", "~38.0", "93%", "#12"),
        mk_row(2, true, false, false, false, "A♥K♥K♣7♦", "0.0%", "1", "2", "10", "88", "~38.4", "94%", "#12"),
        mk_row(2, false, false, false, false, "", "", "", "", "", "", "", "", ""),
        mk_row(1, true, true, false, false, "Wrap", "0.4%", "88", "8", "25", "67", "~35.2", "91%", "#14"),
        mk_row(0, true, true, false, false, "Set", "3.0%", "640", "20", "40", "40", "~26.1", "81%", "—"),
    };
    vb.set_plo_table_rows(std::make_shared<slint::VectorModel<PloTableRowData>>(rows));

    // Top two (13x13) and Made x draw (4x3 with label strips) StrategyGrid samples.
    std::vector<GridSample> plo_grids;
    plo_grids.push_back(grid_sample("Top two (13×13, upper suited / lower unsuited)", app::build_grid(d.root.node, {})));

    app::GridModel md;
    md.columns = 3;
    md.row_labels = {"Top set", "Set", "Two pair", "Top pair"};
    md.col_labels = {"No draw", "Wrap", "Nut FD"};
    const app::Rgb c0 = *app::Rgb::from_hex("#4A8B5C");
    const app::Rgb c1 = *app::Rgb::from_hex("#C85A4A");
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 3; ++c) {
        const int idx = r * 3 + c;
        app::GridCell cell;
        cell.cls = idx;
        cell.label = (r == 0 && c == 2) ? "" : std::to_string(15 + idx * 7);
        cell.state = (r == 0 && c == 2) ? app::CellState::kBlocked : app::CellState::kInRange;
        cell.fill = 0.7f;
        cell.fill_h = 0.7f;
        cell.text_color = c1.legible_text();
        if (cell.state == app::CellState::kInRange) {
          md.bands.push_back({idx, 0, 0.0f, 0.35f, c0});
          md.bands.push_back({idx, 1, 0.35f, 1.0f, c1});
        }
        md.cells.push_back(cell);
      }
    }
    plo_grids.push_back(grid_sample("Made × draw (with row & column label strips)", md));

    // PL7e: Key cards (13 x 4: ranks A..2 across, suits down; board cards dead, corner = change of the most
    // aggressive action vs the whole range). A hand-made "holds" page over the sample node's actions.
    {
      const api::NodeView& kn = d.root.node;
      const size_t na = kn.header.actions.size();
      api::HandTablePage kp;
      kp.available = uint32_t(api::HandTableField::kFreq);
      kp.overlapping = true;
      kp.totals.hands = 400;
      kp.totals.reach = 400;
      kp.totals.combos = 400;
      kp.totals.freq.assign(na, na ? 1.0 / double(na) : 0.0);
      const app::CardMask dead = app::board_mask(kn.header.board);
      for (int card = 0; card < app::kNumCards; ++card) {
        if ((dead >> card) & 1u) continue;
        if (card % 7 == 3) continue;  // a few cards no hand holds: "not in range"
        api::HandTableRow r;
        r.key = app::key_card_row_key(card);
        r.order = uint64_t(card);
        r.hands = uint32_t(20 + card % 11);
        r.reach = r.hands;
        r.combos = r.hands;
        r.freq.assign(na, 0.0);
        if (na > 0) {
          const double agg = 0.15 + 0.7 * double((card * 37) % 52) / 51.0;  // the most aggressive action's share
          const auto order = app::band_permutation(kn.header.actions, app::BandOrder::kAggressiveFirst);
          r.freq[size_t(order.front())] = na > 1 ? agg : 1.0;
          for (size_t a = 1; a < na; ++a) r.freq[size_t(order[a])] = (1.0 - agg) / double(na - 1);
        }
        kp.rows.push_back(std::move(r));
      }
      plo_grids.push_back(grid_sample("Key cards (13 × 4; corner: change vs the whole range)",
                                      app::build_key_cards_grid(kn, kp, {}, kn.header.actor).grid));
    }
    g.set_plo_grid_samples(std::make_shared<slint::VectorModel<GridSample>>(plo_grids));

    // PLO Hands table sample (no 4x4 matrix).
    app::ComboTable ht;
    ht.title = "Top set · Nut FD — 130 hands";
    ht.caption = "Showing 1–2 of 130 hands · Hands in a bucket share a strategy (≈)";
    ht.columns = {"Chk", "B15", "B20", "EV", "Eq", "Bucket"};
    app::ComboTable::Row hr1, hr2;
    hr1.name = "A♥K♥K♣7♦";
    hr1.values = {"2%", "10%", "88%", "~38.4", "94%", "#12"};
    hr1.weight = 1.0;
    hr2.name = "A♦K♦K♠7♣";
    hr2.values = {"4%", "14%", "82%", "~37.9", "93%", "#12"};
    hr2.weight = 1.0;
    ht.rows = {hr1, hr2};
    ComboDetailFeed hf;
    hf.apply(ht, app::ComboSort::kEv, true);
    ComboSample hs{};
    hs.title = str("PLO Hands table (K=4 cards, no 4×4 matrix, Blueprint Bucket)");
    hs.name = str(ht.title);
    hs.caption = str(ht.caption);
    hs.rows = hf.rows;
    hs.columns = hf.columns;
    hs.class_row = hf.class_row;
    hs.statuses = hf.statuses;
    hs.descriptions = hf.descriptions;
    hs.sort_column = hf.sort_column;
    hs.sort_descending = true;
    g.set_plo_hands_sample(hs);
  }
  g.set_palette_note("Palette: classic, plus the colour-blind preset (Okabe-Ito) on page 1");
}

const char* const kPageNames[] = {"overview", "strategy_grid", "value_maps", "range_grid", "cards", "summary", "combo_detail", "line", "plo_hand_views"};
constexpr int kPages = 9;

// Hover targets per page (window coordinates), so the snapshots show the hover outline.
void hover_for_page(Gallery& g, int page) {
  auto& w = g.window();
  auto move = [&](float x, float y) { w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x, y})); };
  const float cell = 290.0f / 13.0f;
  switch (page) {
    case 1:
      move(g.get_hover_grid_x() + 2.5f * cell, g.get_hover_grid_y() + 2.5f * cell);  // QQ
      break;
    case 3:
      move(g.get_hover_range_x() + 4.5f * cell, g.get_hover_range_y() + 1.5f * cell);  // KTs
      break;
    case 4: {
      // 2♦ in the first picker (560 x 190): columns A..2, rows ♠ ♥ ♦ ♣.
      const float cw = (560.0f - 12 - 18 - 36) / 13, rh = (190.0f - 22 - 16 - 22 - 9) / 4;
      move(g.get_hover_picker_x() + 6 + 18 + 12 * (cw + 3) + cw / 2, g.get_hover_picker_y() + 22 + 16 + 2 * (rh + 3) + rh / 2);
      break;
    }
    default:
      w.dispatch_pointer_exit_event();
  }
}

int run_gallery_headless(const std::string& dir) {
  HeadlessPlatform* platform = install_headless();
  Data d;
  auto g = Gallery::create();
  fill_gallery(*g, d);
  g->show();
  HeadlessWindow* win = platform->last;
  win->set_size(slint::PhysicalSize(slint::Size<uint32_t>{1280, 860}));
  std::filesystem::create_directories(dir);
  int failures = 0;
  // L4: every page in both themes (gallery_p<N>_<name>_light.png, _dark.png).
  for (const ThemeId theme : {ThemeId::Light, ThemeId::Dark}) {
    g->global<ThemeState>().set_id(theme);
    const char* const suffix = theme == ThemeId::Dark ? "_dark" : "_light";
    for (int p = 0; p < kPages; ++p) {
      g->set_page(p);
      win->render_rgba();  // lay out the page, so the hover targets are known
      hover_for_page(*g, p);
      const auto rgba = win->render_rgba();
      const std::string file = dir + "/gallery_p" + std::to_string(p) + "_" + kPageNames[p] + suffix + ".png";
      std::string err;
      if (!isolver::write_png_rgba(file, rgba.data(), win->size_.width, win->size_.height, &err)) {
        std::fprintf(stderr, "isolver-components: %s: %s\n", file.c_str(), err.c_str());
        ++failures;
      } else {
        std::printf("wrote %s\n", file.c_str());
      }
    }
  }
  g->hide();
  return failures ? 1 : 0;
}

int run_gallery_window(double seconds, const std::string& dir) {
  Data d;
  auto g = Gallery::create();
  fill_gallery(*g, d);
  if (!dir.empty()) std::filesystem::create_directories(dir);
  g->show();
  const auto step = std::chrono::milliseconds(int64_t(std::max(0.4, seconds / kPages) * 1000));
  int page = 0;
  slint::Timer timer;
  timer.start(slint::TimerMode::Repeated, step, [&] {
    if (!dir.empty()) {
      hover_for_page(*g, page);
      if (auto buf = g->window().take_snapshot()) {
        const std::string file = dir + "/gallery_window_p" + std::to_string(page) + "_" + kPageNames[page] + ".png";
        if (isolver::write_png_rgba(file, reinterpret_cast<const uint8_t*>(buf->begin()), buf->width(), buf->height()))
          std::printf("wrote %s\n", file.c_str());
      }
    }
    if (++page >= kPages) {
      timer.stop();
      g->hide();
      slint::quit_event_loop();
      return;
    }
    g->set_page(page);
  });
  slint::run_event_loop();
  return 0;
}

// ---- Input-path tests -------------------------------------------------------------------------------------

struct Tester {
  int failures = 0, checks = 0;
  void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) ++failures;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  }
};

struct Rgb8 {
  int r, g, b;
};

int run_tests(const std::string& snapshot_dir) {
  HeadlessPlatform* platform = install_headless();
  Data d;
  const api::NodeView& root = d.root.node;
  auto tb = ComponentTestbed::create();
  // The pixel checks below sample the dark theme's colours (pinned, whatever the default theme is) and
  // the range grid's fill as the gallery's samples set it.
  tb->global<ThemeState>().set_id(ThemeId::Dark);
  tb->set_range_fill(slint::Color::from_rgb_uint8(0xD6, 0xA8, 0x4A));
  tb->show();
  HeadlessWindow* win = platform->last;
  win->set_size(slint::PhysicalSize(slint::Size<uint32_t>{1000, 1000}));
  auto& w = tb->window();
  Tester t;
  std::vector<std::string> events;
  auto saw = [&](const std::string& e) { return std::find(events.begin(), events.end(), e) != events.end(); };
  auto pos = [](float x, float y) { return slint::LogicalPosition(slint::Point<float>{x, y}); };
  auto move = [&](float x, float y) { w.dispatch_pointer_move_event(pos(x, y)); };
  auto press = [&](float x, float y) { w.dispatch_pointer_press_event(pos(x, y), slint::PointerEventButton::Left); };
  auto release = [&](float x, float y) { w.dispatch_pointer_release_event(pos(x, y), slint::PointerEventButton::Left); };
  auto click = [&](float x, float y) { move(x, y), press(x, y), release(x, y); };
  auto key = [&](std::u8string_view k) {
    w.dispatch_key_press_event(slint::SharedString(k));
    w.dispatch_key_release_event(slint::SharedString(k));
  };
  auto key_s = [&](const char* s) { key(std::u8string_view(reinterpret_cast<const char8_t*>(s))); };
  auto with = [&](std::u8string_view modifier, const std::function<void()>& f) {
    w.dispatch_key_press_event(slint::SharedString(modifier));
    f();
    w.dispatch_key_release_event(slint::SharedString(modifier));
  };
  using namespace slint::platform;
  std::vector<uint8_t> frame;
  auto render = [&] { frame = win->render_rgba(); };
  auto pixel = [&](int x, int y) {
    const size_t i = (size_t(y) * win->size_.width + size_t(x)) * 4;
    return Rgb8{frame[i], frame[i + 1], frame[i + 2]};
  };
  auto near = [](Rgb8 a, const app::Rgb& b, int tol = 3) {
    return std::abs(a.r - int(std::lround(b.r * 255))) <= tol && std::abs(a.g - int(std::lround(b.g * 255))) <= tol &&
           std::abs(a.b - int(std::lround(b.b * 255))) <= tol;
  };

  // ---- StrategyGrid at (10, 10), 390 x 390 -------------------------------------------------------------------
  const float gcw = (390.0f - 12) / 13, gp = gcw + 1;  // cell width, pitch
  auto gcx = [&](int c) { return 10 + (c % 13) * gp + gcw / 2; };
  auto gcy = [&](int c) { return 10 + (c / 13) * gp + gcw / 2; };
  app::GridModel grid = app::build_grid(root, {});
  app::ActionFilter filter;
  app::GridInteraction ia;
  StrategyGridFeed gfeed;
  ActionSummaryFeed sfeed;
  auto apply_grid = [&] {
    const app::FilterView fv = app::filter_view(grid, filter);
    gfeed.apply(grid, fv);
    gfeed.set_selection(ia.selection);
    sfeed.apply(grid, fv, filter);
    tb->set_grid_pinned(ia.pinned);
  };
  apply_grid();
  tb->set_grid_cells(gfeed.cells);
  tb->set_grid_bands(gfeed.bands);
  tb->set_grid_descriptions(gfeed.descriptions);
  tb->set_grid_selected(gfeed.selected);
  tb->set_summary_actions(sfeed.actions);
  tb->set_summary_mix(sfeed.mix);
  tb->set_summary_selected(sfeed.selected);
  tb->set_summary_states(sfeed.chip_states);
  tb->on_grid_cell_hovered([&](int c) { events.push_back("hover:" + std::to_string(c)); ia.hover(c); });
  tb->on_grid_cell_clicked([&](int c) { events.push_back("click:" + std::to_string(c)); ia.click(c, false); apply_grid(); });
  tb->on_grid_cell_toggled([&](int c) { events.push_back("toggle:" + std::to_string(c)); ia.click(c, true); apply_grid(); });
  tb->on_grid_cell_activated([&](int c) { events.push_back("activate:" + std::to_string(c)); ia.activate(c); apply_grid(); });
  tb->on_grid_cell_double_clicked([&](int c) { events.push_back("double:" + std::to_string(c)); });
  tb->on_grid_focus_moved([&](int c) { events.push_back("focus:" + std::to_string(c)); ia.focused = c; });
  tb->on_grid_freeze_changed([&](bool f) { events.push_back(std::string("freeze:") + (f ? "1" : "0")); ia.frozen = f; });
  tb->on_summary_action_clicked([&](int a, bool add) {
    events.push_back("action:" + std::to_string(a) + (add ? "+" : ""));
    filter = app::toggled(filter, a, add);
    apply_grid();
  });
  tb->on_summary_filter_cleared([&] { events.push_back("filter-cleared"); filter.clear(); apply_grid(); });

  const int ajs = app::class_at(0, 3);
  move(gcx(ajs), gcy(ajs));
  t.check(tb->get_grid_hovered() == ajs && saw("hover:3") && ia.hovered == ajs,
          "grid: pointer over AJs -> hovered-cell 3, cell-hovered(3) -> GridInteraction.hovered");
  events.clear();
  click(gcx(ajs), gcy(ajs));
  t.check(saw("click:3") && ia.pinned == ajs && tb->get_grid_pinned() == ajs && tb->get_grid_has_focus(),
          "grid: click AJs -> cell-clicked(3) -> pinned, grid focused");
  events.clear();
  with(key_codes::Shift, [&] { click(gcx(app::class_at(0, 5)), gcy(app::class_at(0, 5))); });
  with(key_codes::Control, [&] { click(gcx(app::class_at(1, 2)), gcy(app::class_at(1, 2))); });
  t.check(saw("toggle:5") && saw("toggle:15") && ia.is_selected(5) && ia.is_selected(15) && ia.pinned == ajs &&
              tb->get_grid_selected()->row_count() == 2,
          "grid: Shift-click A9s and Ctrl-click KQs -> cell-toggled -> selection of 2, pin kept");
  events.clear();
  key(key_codes::RightArrow);
  key(key_codes::DownArrow);
  t.check(saw("focus:4") && saw("focus:17") && tb->get_grid_focus() == 17 && ia.focused == 17,
          "grid: Right, Down from the pin AJs -> focus-cell 4, 17");
  key(key_codes::Return);
  t.check(saw("activate:17") && ia.pinned == 17, "grid: Return -> cell-activated(17) -> pinned");
  events.clear();
  key(key_codes::Escape);
  t.check(events.empty(), "grid: Escape is left to the window (not consumed by the grid)");
  w.dispatch_key_press_event(slint::SharedString(key_codes::Alt));
  t.check(saw("freeze:1") && ia.frozen, "grid: Alt pressed -> freeze-changed(true)");
  events.clear();
  const int before_freeze = ia.hovered;
  move(gcx(0), gcy(0));
  t.check(saw("hover:0") && ia.hovered == before_freeze && before_freeze != 0, "grid: hover while frozen is reported but ignored by GridInteraction");
  w.dispatch_key_release_event(slint::SharedString(key_codes::Alt));
  t.check(saw("freeze:0") && !ia.frozen, "grid: Alt released -> freeze-changed(false)");
  events.clear();
  move(5, 5);
  t.check(tb->get_grid_hovered() == -1 && saw("hover:-1"), "grid: pointer leaves -> hovered-cell -1, cell-hovered(-1)");
  // ⌥ freeze cannot get stuck: focus moves away while Alt is held, the release goes elsewhere.
  events.clear();
  tb->invoke_focus_grid();
  w.dispatch_key_press_event(slint::SharedString(key_codes::Alt));
  const bool frozen_by_key = ia.frozen && saw("freeze:1");
  tb->invoke_focus_range();
  slint::platform::update_timers_and_animations();  // runs `changed has-focus`
  const bool released_on_blur = !ia.frozen && saw("freeze:0") && !tb->get_grid_freeze();
  w.dispatch_key_release_event(slint::SharedString(key_codes::Alt));
  t.check(frozen_by_key && released_on_blur, "grid: Alt pressed (grid focused) freezes; focus moving away releases the freeze");
  // ⌥ freeze without keyboard focus (focus is on the range grid): follows the Alt modifier of pointer events.
  events.clear();
  w.dispatch_key_press_event(slint::SharedString(key_codes::Alt));
  move(gcx(ajs), gcy(ajs));
  const bool frozen_by_pointer = ia.frozen && saw("freeze:1") && ia.hovered != ajs;
  move(gcx(0), gcy(0));
  const bool still_frozen = ia.frozen && ia.hovered != 0;
  w.dispatch_key_release_event(slint::SharedString(key_codes::Alt));  // not seen by the grid
  move(gcx(1), gcy(1));
  t.check(frozen_by_pointer && still_frozen && saw("freeze:0") && !ia.frozen && ia.hovered == 1,
          "grid: without focus, a move with Alt held freezes, hovers are ignored; the next move without Alt "
          "unfreezes and the hover follows again");
  // Release while the pointer rests: the current hover is reported again.
  events.clear();
  tb->invoke_focus_grid();
  w.dispatch_key_press_event(slint::SharedString(key_codes::Alt));
  move(gcx(2), gcy(2));
  const bool held = ia.frozen && ia.hovered == 1;
  w.dispatch_key_release_event(slint::SharedString(key_codes::Alt));
  t.check(held && !ia.frozen && ia.hovered == 2, "grid: Alt released -> the hover reached while frozen is reported again");
  move(5, 5);

  // Pixels: band colours at the bottom of in-range cells (fill = weight), not-in-range grey.
  render();
  {
    int checked = 0, wrong = 0;
    std::string first_wrong;
    auto sample = [&](int cls, float x, float y, const app::Rgb& want) {
      ++checked;
      const Rgb8 got = pixel(int(x), int(y));
      if (near(got, want)) return;
      if (wrong++ == 0)
        first_wrong = "; first: " + grid.cells[size_t(cls)].label + " got " + std::to_string(got.r) + "," + std::to_string(got.g) +
                      "," + std::to_string(got.b) + " want " + want.hex();
    };
    for (const auto& c : grid.cells) {
      const float x0 = 10 + (c.cls % 13) * gp, y1 = 10 + (c.cls / 13) * gp + gcw;
      // L2: the light theme tints selected cells (GridColors.multi-select, yellow at 25 %).
      if (std::find(ia.selection.begin(), ia.selection.end(), c.cls) != ia.selection.end()) continue;
      if (c.state == app::CellState::kNotInRange) {
        // The grid greys of the testbed's theme (GridColors.nir / nir-pair; the model marks the lighter cells).
        const auto& gc = tb->global<GridColors>();
        const slint::Color grey = c.light_backdrop ? gc.get_nir_pair() : gc.get_nir();
        sample(c.cls, x0 + gcw / 2, y1 - 5, app::Rgb{grey.red() / 255.0, grey.green() / 255.0, grey.blue() / 255.0});
        continue;
      }
      for (const auto& b : grid.bands) {
        if (b.cell != c.cls || b.x1 - b.x0 < 0.3f || c.fill < 0.3f) continue;
        sample(c.cls, x0 + (b.x0 + b.x1) / 2 * gcw, y1 - 5, b.color);
        break;
      }
    }
    t.check(checked > 100 && wrong == 0, "grid pixels: " + std::to_string(checked) + " cells sampled, " +
                                             std::to_string(wrong) + " wrong (band colours, not-in-range grey)" + first_wrong);
  }

  // S2 U4b: value views colour the whole in-range cell (full-height heat, not the darkened backdrop), and
  // Show Folded Hands outlines its classes (GridColors.folded, light on both themes' greys).
  {
    app::GridOptions vo;
    vo.mode = app::ViewMode::kEv;
    const app::GridModel heat = app::build_grid(root, vo);
    StrategyGridFeed hfeed;
    hfeed.apply(heat);
    tb->set_grid_cells(hfeed.cells);
    tb->set_grid_bands(hfeed.bands);
    std::vector<int> outlined;
    for (const auto& c : heat.cells)
      if (c.state == app::CellState::kNotInRange && outlined.size() < 5) outlined.push_back(c.cls);
    auto om = std::make_shared<slint::VectorModel<int>>(outlined);
    tb->set_grid_outlined(om);
    render();
    int checked = 0, wrong = 0, edges = 0;
    for (const auto& c : heat.cells) {
      if (c.state != app::CellState::kInRange ||
          std::find(ia.selection.begin(), ia.selection.end(), c.cls) != ia.selection.end())
        continue;
      const float x0 = 10 + (c.cls % 13) * gp, y0 = 10 + (c.cls / 13) * gp;
      ++checked;
      wrong += !near(pixel(int(x0 + gcw * 0.85f), int(y0 + gcw * 0.6f)), c.background, 4);  // clear of the label
    }
    // The outline is GridColors.folded in both themes (a light outline on the not-in-range grey), and it
    // stands out from both not-in-range greys (WCAG non-text contrast, 3:1), so it is not merely the token
    // read back.
    auto rgb = [](const slint::Color& c) {
      return app::Rgb{c.red() / 255.0, c.green() / 255.0, c.blue() / 255.0};
    };
    double folded_contrast = 21;
    for (const ThemeId theme : {ThemeId::Light, ThemeId::Dark}) {
      tb->global<ThemeState>().set_id(theme);
      render();
      const slint::Color f = tb->global<GridColors>().get_folded();
      folded_contrast = std::min({folded_contrast, rgb(f).contrast(rgb(tb->global<GridColors>().get_nir())),
                                  rgb(f).contrast(rgb(tb->global<GridColors>().get_nir_pair()))});
      for (const int k : outlined) {
        const float x0 = 10 + (k % 13) * gp, y0 = 10 + (k / 13) * gp;
        edges += near(pixel(int(x0 + 1.5f), int(y0 + gcw / 2)), app::Rgb{f.red() / 255.0, f.green() / 255.0, f.blue() / 255.0}, 40);
      }
    }
    t.check(checked > 50 && wrong == 0 && edges == 2 * int(outlined.size()) && !outlined.empty() &&
                folded_contrast >= 3.0,
            "grid (U4b): EV view -> " + std::to_string(checked) + " in-range cells in full heat colour (" +
                std::to_string(wrong) + " wrong); " + std::to_string(edges) + "/" +
                std::to_string(2 * outlined.size()) +
                " folded-hand outlines drawn (light and dark), contrast to the not-in-range greys at least " +
                std::to_string(folded_contrast).substr(0, 4) + ":1");
    tb->set_grid_outlined(std::make_shared<slint::VectorModel<int>>());
    tb->set_grid_cells(gfeed.cells);
    tb->set_grid_bands(gfeed.bands);
  }

  // ---- ActionSummary at (10, 600), 780 x 64: filter loop -----------------------------------------------------
  // L2 action boxes (display order: Bet 18, Check), up to four per row sharing the width: 6 px padding and
  // gaps, 50 px high, so with two actions box k spans x 16 + k * 387 .. + 381 from y 606.
  render();
  {
    const float chip_y = 600 + 6 + 25;
    events.clear();
    click(40, chip_y);  // the first chip: Bet 18 (engine index 1)
    const bool first = saw("action:1") && filter == app::ActionFilter{1} && !tb->get_summary_has_focus();
    std::vector<int> states;
    for (size_t i = 0; i < tb->get_summary_states()->row_count(); ++i) states.push_back(*tb->get_summary_states()->row_data(i));
    t.check(first && states == std::vector<int>{1, 2}, "summary: click Bet 18 -> action-clicked(1) -> filter {1}, chips selected / dimmed, no focus taken");
    // The check band of a mixed cell is now drawn at 25% alpha.
    render();
    int dimmed = 0, total = 0;
    for (const auto& b : grid.bands) {
      if (b.action != 0 || b.x1 - b.x0 < 0.3f || grid.cells[size_t(b.cell)].fill < 0.3f) continue;
      const float x0 = 10 + (b.cell % 13) * gp, y1 = 10 + (b.cell / 13) * gp + gcw;
      ++total;
      dimmed += !near(pixel(int(x0 + (b.x0 + b.x1) / 2 * gcw), int(y1 - 3)), b.color, 10);
    }
    t.check(total > 10 && dimmed == total, "grid pixels: " + std::to_string(dimmed) + " of " + std::to_string(total) +
                                               " Check bands dimmed by the filter");
    events.clear();
    with(key_codes::Control, [&] { click(600, chip_y); });  // second box (Check) with Ctrl: add
    t.check(saw("action:0+") && filter == (app::ActionFilter{0, 1}), "summary: Ctrl-click Check -> action-clicked(0, add) -> filter {0, 1}");
    // A click does not focus the summary: Space (units) and Esc (unpin, then filters) reach the window.
    events.clear();
    key(key_codes::Space);
    key(key_codes::Escape);
    t.check(events.empty() && filter == (app::ActionFilter{0, 1}) && !tb->get_summary_has_focus(),
            "summary: after chip clicks, Space and Escape are not consumed by the summary");
    tb->invoke_focus_summary();
    key(key_codes::Escape);
    t.check(saw("filter-cleared") && filter.empty() && tb->get_summary_selected()->row_count() == 0,
            "summary: keyboard focus (focus-summary) + Escape -> filter-cleared -> no filter");
    events.clear();
    key(key_codes::Escape);
    t.check(!saw("filter-cleared"), "summary: Escape without a filter is not consumed");
    tb->set_summary_focus(1);
    key(key_codes::Space);
    t.check(saw("action:0") && filter == app::ActionFilter{0}, "summary: keyboard focus chip 2 + Space -> action-clicked(0)");
  }

  // ---- RangeGrid at (410, 10), 390 x 390: paint loop ---------------------------------------------------------
  {
    RangeEditor ed(app::board_mask(d.flop));
    int undo_steps = 0;
    ed.on_undo = [&](const app::RangeStroke::Undo&) { ++undo_steps; };
    ed.on_brush_changed = [&] { tb->set_range_brush(ed.brush()); };
    tb->set_range_weights(ed.feed.weights);
    tb->set_range_labels(ed.feed.labels);
    tb->set_range_blocked(ed.feed.blocked);
    tb->set_range_texts(ed.feed.texts);
    tb->set_range_descriptions(ed.feed.descriptions);
    tb->on_range_stroke_started([&](int c, bool erase, bool rect) {
      events.push_back("stroke:" + std::to_string(c) + (erase ? "e" : "") + (rect ? "r" : ""));
      ed.stroke_started(c, erase, rect);
    });
    tb->on_range_stroke_moved([&](int c) { events.push_back("moved:" + std::to_string(c)); ed.stroke_moved(c); });
    tb->on_range_paint_finished([&] { events.push_back("finished"); ed.stroke_finished(); });
    tb->on_range_key_painted([&](int c, bool erase) { events.push_back("key:" + std::to_string(c) + (erase ? "e" : "")); ed.key_painted(c, erase); });
    tb->on_range_brush_preset_requested([&](int i) { events.push_back("preset:" + std::to_string(i)); ed.brush_preset(i); });
    tb->on_range_paint([&](int c, float wt) { events.push_back("paint:" + std::to_string(c) + "@" + std::to_string(int(wt * 100))); });
    tb->on_range_cell_pinned([&](int c) { events.push_back("pin:" + std::to_string(c)); });
    auto rcx = [&](int c) { return 410 + (c % 13) * gp + gcw / 2; };
    auto rcy = [&](int c) { return 10 + (c / 13) * gp + gcw / 2; };
    auto cw_of = [&](int c) { return app::class_weights(ed.weights(), app::board_mask(d.flop))[size_t(c)]; };
    events.clear();
    // Drag AA -> AKs -> AQs.
    move(rcx(0), rcy(0));
    press(rcx(0), rcy(0));
    move(rcx(1), rcy(1));
    move(rcx(1) + 3, rcy(1));  // same cell: no second report
    move(rcx(2), rcy(2));
    release(rcx(2), rcy(2));
    t.check(saw("stroke:0") && saw("moved:1") && saw("moved:2") && saw("finished") &&
                std::count(events.begin(), events.end(), std::string("moved:1")) == 1,
            "range: press AA, drag over AKs and AQs, release -> stroke-started(0), stroke-moved(1), (2), paint-finished");
    t.check(cw_of(0) == 1 && cw_of(1) == 1 && cw_of(2) == 1 && undo_steps == 1 && *ed.feed.weights->row_data(1) == 1.0f,
            "range: the three classes painted at the brush (100%), one undo step, model updated");
    t.check(saw("paint:0@100") && saw("paint:2@100"), "range: the S0 paint(class, weight) callback still fires");
    render();
    t.check(near(pixel(int(rcx(0)), int(rcy(0) + gcw / 2 - 2)), *app::Rgb::from_hex("#D6A84A")),
            "range pixels: AA filled with the fill colour");
    // A board-blocked pair (88 here) keeps its own background, distinct from the not-in-range greys, and its
    // hatch shows on it, in both themes (on a trips board the pair would otherwise read as not in range).
    {
      const int c88 = app::class_at(6, 6);
      std::vector<bool> blocked(169, false);
      blocked[size_t(c88)] = true;
      tb->set_range_blocked(std::make_shared<slint::VectorModel<bool>>(blocked));
      auto diff = [](Rgb8 a, slint::Color b) {
        return std::max({std::abs(a.r - int(b.red())), std::abs(a.g - int(b.green())), std::abs(a.b - int(b.blue()))});
      };
      for (const ThemeId theme : {ThemeId::Light, ThemeId::Dark}) {
        tb->global<ThemeState>().set_id(theme);
        render();
        const auto& gc = tb->global<GridColors>();
        const float x0 = 410 + (c88 % 13) * gp, y0 = 10 + (c88 / 13) * gp;
        // Background: near the bottom-right corner, between two hatch lines (viewbox 9, 9; lines at x + y = 10, 15).
        const Rgb8 bg = pixel(int(x0 + gcw * 0.9f), int(y0 + gcw * 0.9f));
        // Hatch: the strongest contrast along the diagonal x + y = 15 (anti-aliased, so take the best pixel).
        int hatch = 0;
        for (float u = 0.6f; u <= 0.9f; u += 0.05f)
          for (int dx = -1; dx <= 1; ++dx) hatch = std::max(hatch, diff(pixel(int(x0 + gcw * u) + dx, int(y0 + gcw * (1.5f - u))), slint::Color::from_rgb_uint8(uint8_t(bg.r), uint8_t(bg.g), uint8_t(bg.b))));
        const char* name = theme == ThemeId::Dark ? "dark" : "light";
        t.check(diff(bg, gc.get_blocked()) <= 3 && diff(bg, gc.get_nir_pair()) > 20 && diff(bg, gc.get_nir()) > 20,
                std::string("range pixels (") + name + "): a blocked pair has the blocked background, not a not-in-range grey");
        t.check(hatch > 25, std::string("range pixels (") + name + "): the hatch on a blocked pair is visible (contrast " +
                                std::to_string(hatch) + ")");
      }
      tb->global<ThemeState>().set_id(ThemeId::Dark);
      tb->set_range_blocked(ed.feed.blocked);
    }
    // A click on a class already at the brush weight clears it.
    click(rcx(1), rcy(1));
    t.check(cw_of(1) == 0 && undo_steps == 2, "range: click on AKs at the brush weight -> cleared (toggle), undo step 2");
    // Alt: erase.
    events.clear();
    with(key_codes::Alt, [&] { click(rcx(0), rcy(0)); });
    t.check(saw("stroke:0e") && cw_of(0) == 0, "range: Alt-click AA -> stroke-started(erase) -> 0");
    // U6 M1: Ctrl-click, Meta (Cmd)-click, and right-click pin a cell without painting it.
    {
      const double w_before_c = cw_of(2);
      const double w_before_m = cw_of(3);
      const double w_before_r = cw_of(4);
      events.clear();
      with(key_codes::Control, [&] { click(rcx(2), rcy(2)); });
      t.check(saw("pin:2") && !saw("stroke:2") && cw_of(2) == w_before_c,
              "range: Ctrl-click AQs -> cell-pinned(2) without painting");
      events.clear();
      with(key_codes::Meta, [&] { click(rcx(3), rcy(3)); });
      t.check(saw("pin:3") && !saw("stroke:3") && cw_of(3) == w_before_m,
              "range: Meta/Cmd-click AJs -> cell-pinned(3) without painting");
      events.clear();
      move(rcx(4), rcy(4));
      w.dispatch_pointer_press_event(pos(rcx(4), rcy(4)), slint::PointerEventButton::Right);
      w.dispatch_pointer_release_event(pos(rcx(4), rcy(4)), slint::PointerEventButton::Right);
      t.check(saw("pin:4") && !saw("stroke:4") && cw_of(4) == w_before_r,
              "range: right-click ATs -> cell-pinned(4) without painting");
    }
    // Shift: rectangle KK..33-ish (rows 1-3, columns 1-3), then shrink back to 2 x 1.
    events.clear();
    w.dispatch_key_press_event(slint::SharedString(key_codes::Shift));
    move(rcx(app::class_at(1, 1)), rcy(app::class_at(1, 1)));
    press(rcx(app::class_at(1, 1)), rcy(app::class_at(1, 1)));
    move(rcx(app::class_at(3, 3)), rcy(app::class_at(3, 3)));
    int rect = 0;
    for (int r = 1; r <= 3; ++r)
      for (int c = 1; c <= 3; ++c) rect += cw_of(app::class_at(r, c)) > 0.99;
    move(rcx(app::class_at(2, 1)), rcy(app::class_at(2, 1)));
    release(rcx(app::class_at(2, 1)), rcy(app::class_at(2, 1)));
    w.dispatch_key_release_event(slint::SharedString(key_codes::Shift));
    t.check(saw("stroke:14r") && rect == 9 && cw_of(app::class_at(3, 3)) == 0 && cw_of(app::class_at(2, 1)) > 0.99,
            "range: Shift-drag KK -> JJ paints a 3 x 3 rectangle, shrinking it restores the rest");
    // Keyboard: 2 = 50% brush, arrows, Space paints, Delete erases.
    events.clear();
    tb->invoke_focus_range();
    key_s("2");
    t.check(saw("preset:2") && ed.brush() == 0.5f, "range: key 2 -> brush-preset-requested(2) -> brush 50%");
    tb->set_range_focus(app::class_at(5, 5));
    key(key_codes::RightArrow);
    key(key_codes::Space);
    const int k = app::class_at(5, 6);
    t.check(saw("key:" + std::to_string(k)) && std::fabs(cw_of(k) - 0.5) < 1e-6, "range: Right + Space -> key-painted -> 50%");
    key(key_codes::Delete);
    t.check(saw("key:" + std::to_string(k) + "e") && cw_of(k) == 0, "range: Delete -> key-painted(erase) -> 0");
    // A drag that leaves the grid paints nothing outside it (Swift GridGeometry.hit returns nil there).
    {
      const auto before = app::class_weights(ed.weights(), app::board_mask(d.flop));
      const int start = app::class_at(4, 8);  // 94s
      events.clear();
      move(rcx(start), rcy(start));
      press(rcx(start), rcy(start));
      move(820, rcy(app::class_at(5, 0)));
      move(900, rcy(app::class_at(9, 0)));
      move(rcx(app::class_at(12, 3)), 420);
      release(rcx(app::class_at(12, 3)), 420);
      const auto after = app::class_weights(ed.weights(), app::board_mask(d.flop));
      int changed = 0;
      for (int c = 0; c < 169; ++c) changed += c != start && after[size_t(c)] != before[size_t(c)];
      t.check(changed == 0 && after[size_t(start)] > 0 && !saw("moved:" + std::to_string(app::class_at(5, 12))) &&
                  saw("finished"),
              "range: press 94s, drag out past the right and bottom edges -> only 94s painted (" + std::to_string(changed) +
                  " others changed)");
      // A ⇧-rectangle still clamps: overshooting the bottom-right corner spans to 22.
      events.clear();
      w.dispatch_key_press_event(slint::SharedString(key_codes::Shift));
      move(rcx(app::class_at(11, 11)), rcy(app::class_at(11, 11)));
      press(rcx(app::class_at(11, 11)), rcy(app::class_at(11, 11)));
      move(990, 420);
      release(990, 420);
      w.dispatch_key_release_event(slint::SharedString(key_codes::Shift));
      const auto rect_after = app::class_weights(ed.weights(), app::board_mask(d.flop));
      t.check(rect_after[size_t(app::class_at(12, 12))] > 0.49f && rect_after[size_t(app::class_at(11, 12))] > 0.49f,
              "range: Shift-drag 33 past the corner -> the rectangle clamps to 22");
    }
    // WeightBar: the slider follows the brush after the user dragged it (the binding is not lost).
    {
      tb->set_brush_text(slint::SharedString(ed.brush_text()));
      ed.on_brush_changed = [&] {
        tb->set_range_brush(ed.brush());
        tb->set_brush_text(slint::SharedString(ed.brush_text()));
      };
      std::vector<float> reported;
      tb->on_brush_weight_changed([&](float wt) { reported.push_back(wt); ed.set_brush(wt); });
      slint::platform::update_timers_and_animations();
      const float initial = tb->get_brush_slider_percent();
      // The slider sits after the "Weight" label: drag from its left part to the right.
      move(560 + 70, 470 + 14);
      press(560 + 70, 470 + 14);
      move(560 + 110, 470 + 14);
      move(560 + 150, 470 + 14);
      release(560 + 150, 470 + 14);
      slint::platform::update_timers_and_animations();
      const float dragged = tb->get_brush_slider_percent();
      t.check(std::fabs(initial - 50) < 0.5f && !reported.empty() && std::fabs(dragged - 50) > 1 &&
                  std::fabs(ed.brush() * 100 - dragged) < 1.0f,
              "weight bar: drag the slider " + std::to_string(int(initial)) + "% -> " + std::to_string(int(dragged)) +
                  "% -> weight-changed -> brush " + ed.brush_text());
      tb->invoke_focus_range();
      key_s("4");
      slint::platform::update_timers_and_animations();
      const float after4 = tb->get_brush_slider_percent();
      key_s("0");
      slint::platform::update_timers_and_animations();
      const float after0 = tb->get_brush_slider_percent();
      t.check(std::fabs(after4 - 100) < 0.5f && std::fabs(after0) < 0.5f && ed.brush() == 0.0f,
              "weight bar: after a drag, keys 4 and 0 still move the slider (" + std::to_string(after4) + ", " +
                  std::to_string(after0) + ")");
    }
  }

  // ---- CardPicker at (10, 410), 520 x 170 and BoardSlots at (560, 410) ----------------------------------------
  {
    CardPickerFeed cf;
    cf.apply(app::picker_cards(d.chance, -1), false);
    tb->set_picker_cards(cf.cards);
    tb->set_picker_descriptions(cf.descriptions);
    app::CardTyping typing;
    std::vector<int> picks;
    std::vector<std::string> typed_texts;
    tb->on_picker_picked([&](int c) { picks.push_back(c); });
    tb->on_picker_typed([&](slint::SharedString s) {
      typed_texts.emplace_back(std::string_view(s.data(), s.size()));
      if (auto c = typing.feed(std::string_view(s.data(), s.size()))) picks.push_back(*c);
    });
    const float pcw = (520.0f - 12 - 18 - 36) / 13, prh = (170.0f - 22 - 16 - 22 - 9) / 4;
    auto pcx = [&](int c) { return 10 + 6 + 18 + app::picker_column(c) * (pcw + 3) + pcw / 2; };
    auto pcy = [&](int c) { return 410 + 22 + 16 + app::picker_row(c) * (prh + 3) + prh / 2; };
    render();
    click(pcx(card("8d")), pcy(card("8d")));
    t.check(picks == std::vector<int>{card("8d")}, "picker: click 8d -> picked(8d)");
    click(pcx(card("Qs")), pcy(card("Qs")));
    t.check(picks.size() == 1, "picker: click the dead Qs -> nothing");
    move(pcx(card("2d")), pcy(card("2d")));
    t.check(tb->get_picker_hovered() == card("2d"), "picker: hover 2d (isomorphic) -> hovered-card, its description in the title");
    picks.clear();
    key_s("7");
    key_s("h");
    t.check(picks == std::vector<int>{card("7h")}, "picker: typing 7 h -> typed() -> CardTyping -> 7h");
    picks.clear();
    key_s("8");
    with(key_codes::Shift, [&] { key_s("D"); });
    t.check(picks == std::vector<int>{card("8d")} && typed_texts == std::vector<std::string>{"7", "h", "8", "D"},
            "picker: 8 then Shift+D -> 8d (Shift itself is not typed)");
    tb->set_picker_focus(-1);
    key(key_codes::Space);
    key(key_codes::Delete);
    key(key_codes::F1);
    with(key_codes::Control, [] {});
    t.check(typed_texts.size() == 4, "picker: Space without a focus card, Delete, F1 and Ctrl are not typed (" +
                                         std::to_string(typed_texts.size() - 4) + " extra)");
    picks.clear();
    tb->set_picker_focus(card("As"));
    key(key_codes::RightArrow);
    key(key_codes::DownArrow);
    key(key_codes::Return);
    t.check(tb->get_picker_focus() == card("Kh") && picks == std::vector<int>{card("Kh")},
            "picker: Right, Down from A♠ -> K♥, Return -> picked(Kh)");

    BoardFeed bf;
    bf.apply(d.flop, 5, false);
    tb->set_board_slots(bf.slots);
    int slot = -1;
    tb->on_board_slot_clicked([&](int s) { slot = s; });
    render();
    click(560 + 3 * 34 + 6 + 15, 430);  // the turn slot: 30 px cards, 4 px spacing, 6 px gap before the turn
    t.check(slot == 3, "board: click the empty turn slot -> slot-clicked(3)");
  }

  // ---- ComboDetail at (10, 680), 780 x 190 -------------------------------------------------------------------
  {
    app::ComboTableOptions o;
    int offsuit = -1;  // the in-range offsuit class with the most weight: 12 rows with a strategy each
    for (const auto& c : grid.cells)
      if (c.state == app::CellState::kInRange && c.label.back() == 'o' && (offsuit < 0 || c.fill > grid.cells[size_t(offsuit)].fill))
        offsuit = c.cls;
    app::ComboTable table = app::combo_table(root, root.header.actor, offsuit, o);
    ComboDetailFeed df;
    df.apply(table, o.sort, o.descending);
    tb->set_combo_rows(df.rows);
    tb->set_combo_columns(df.columns);
    tb->set_combo_matrix(df.matrix);
    tb->set_combo_matrix_rows(df.matrix_rows);
    tb->set_combo_matrix_columns(df.matrix_columns);
    tb->set_combo_sort_column(df.sort_column);
    tb->set_combo_statuses(df.statuses);
    tb->set_combo_title(str(df.title));
    tb->set_combo_caption(str(df.caption));
    std::string copied;
    tb->on_combo_sort_requested([&](int col) {
      if (auto s = app::sort_on_click(table, col, df.sort_column, df.descending)) {
        const bool desc = s->descending;
        app::sort_combo_table(table, s->sort, desc);
        df.apply(table, s->sort, desc);
        tb->set_combo_rows(df.rows);
        tb->set_combo_matrix(df.matrix);
        tb->set_combo_sort_column(df.sort_column);
        tb->set_combo_sort_descending(desc);
      }
    });
    tb->on_combo_copy_requested([&] { copied = app::combo_table_tsv(table); });
    render();
    const float table_x = 10 + 12 + 24 + 4 * (38 + 3) + 12, header_y = 680 + 26 + 8;
    const int weight_col = int(table.columns.size());  // "Weight" is the last column
    click(table_x + 52 + 84 + (weight_col - 1) * 50 + 25, header_y);
    t.check(tb->get_combo_sort_column() == weight_col && table.rows.front().weight >= table.rows.back().weight,
            "combo: click the Weight header -> sort-requested -> sorted by weight");
    click(table_x + 10, header_y);
    t.check(tb->get_combo_sort_column() == 0 && table.rows.front().source == 0,
            "combo: click the combo header -> combo order (sort-column " + std::to_string(tb->get_combo_sort_column()) +
                ", first row source " + std::to_string(table.rows.front().source) + ")");
    click(10 + 780 - 6 - 24, 680 + 12);
    t.check(copied.rfind("combo\t", 0) == 0, "combo: Copy -> copy-requested -> TSV with a header");
    // Narrow panel: the table scrolls horizontally instead of clipping its last columns.
    const bool fits_wide = !tb->get_combo_overflows();
    tb->set_combo_width(330);
    render();
    const bool overflows = tb->get_combo_overflows();
    move(10 + 300, 680 + 100);
    w.dispatch_pointer_scroll_event(pos(10 + 300, 680 + 100), -200, 0);
    // Wheel scrolling is animated (real time): poll until it moved, at most 3 s.
    float scrolled = 0;
    for (int i = 0; i < 150 && scrolled <= 20; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      slint::platform::update_timers_and_animations();
      scrolled = tb->get_combo_scroll_x();
    }
    t.check(fits_wide && overflows && scrolled > 20,
            "combo: 780 px fits; 330 px overflows and scrolls horizontally (" + std::to_string(int(scrolled)) + " px" + (fits_wide ? "" : ", 780 px overflows") + (overflows ? "" : ", 330 px fits") + ")");
    tb->set_combo_width(780);
  }

  // ---- LineView at (10, 880), 780 x 110 ---------------------------------------------------------------------
  {
    LineFeed lf;
    const auto boxes = line_of(d.turn);
    lf.apply(boxes, false);
    tb->set_line_boxes(lf.boxes);
    std::vector<std::string> got;
    tb->on_line_action_clicked([&](int b, int a) { got.push_back("action:" + std::to_string(b) + ":" + std::to_string(a)); });
    tb->on_line_chance_clicked([&](int b) { got.push_back("chance:" + std::to_string(b)); });
    render();
    // L2 chip columns: pad 4, the Root chip 44, gap 6, then columns of 110 + 6 (five control heights since the
    // Browser follow-up's "Bet 18 (32.7%)" chips); chips from y 19, 20 high + 2.
    const float x0 = 10 + 4 + 44 + 6, pitch = 110 + 6, top = 880 + 19;
    click(x0 + 0 * pitch + 40, top + 1 * 22 + 10);  // box 0, second entry (Check, engine 0)
    click(x0 + 3 * pitch + 22, top + 21);           // box 3: the turn's card chip (44 x 42)
    t.check(got == std::vector<std::string>{"action:0:0", "chance:3"},
            "line: click Check in the root box -> action-clicked(0, 0); click the turn card -> chance-clicked(3)");
  }

  // ---- PL7: StrategyGrid with Made x draw label strips (row-labels / col-labels) ----------------------------
  {
    app::GridModel md;
    md.columns = 3;
    md.row_labels = {"Top set", "Set", "Two pair"};
    md.col_labels = {"No draw", "Wrap", "Nut FD"};
    const app::Rgb col_ok = *app::Rgb::from_hex("#4A8B5C");
    for (int i = 0; i < 9; ++i) {
      app::GridCell cell;
      cell.cls = i;
      cell.label = std::to_string(i);
      cell.state = app::CellState::kInRange;
      cell.fill = 1.0f;
      cell.fill_h = 1.0f;
      cell.text_color = col_ok.legible_text();
      md.bands.push_back({i, 0, 0.0f, 1.0f, col_ok});
      md.cells.push_back(cell);
    }
    StrategyGridFeed mdf;
    mdf.apply(md);
    int md_clicked = -1;
    tb->set_grid_cells(mdf.cells);
    tb->set_grid_bands(mdf.bands);
    tb->set_grid_descriptions(mdf.descriptions);
    tb->set_grid_columns(3);
    tb->set_grid_row_labels(mdf.row_labels);
    tb->set_grid_col_labels(mdf.col_labels);
    tb->on_grid_cell_clicked([&](int c) { md_clicked = c; });
    render();
    // StrategyGrid at (10, 10) 390x390 with row strip (~66px) & col strip (~22px): click center of grid (cell 4).
    click(10 + 66 + (390 - 66) / 2, 10 + 22 + (390 - 22) / 2);
    t.check(md_clicked == 4,
            "strategy_grid label strips: click middle cell of 3x3 Made x draw grid -> cell 4 (got " +
                std::to_string(md_clicked) + ")");
    // Restore default square grid props.
    tb->set_grid_columns(0);
    tb->set_grid_row_labels(std::make_shared<slint::VectorModel<slint::SharedString>>());
    tb->set_grid_col_labels(std::make_shared<slint::VectorModel<slint::SharedString>>());
  }

  // ---- PL7: HandClassTable at (800, 600), 190 x 390 (pointer + treegrid keyboard input) ---------------------
  {
    const auto& vb = tb->global<ViewsBridge>();
    vb.set_has_source(true);
    vb.set_is_omaha(true);
    vb.set_plo_focus_row(-1);
    std::vector<PloTableRowData> rows(3);
    for (int i = 0; i < 3; ++i) {
      rows[size_t(i)].depth = 0;
      rows[size_t(i)].loaded = true;
      rows[size_t(i)].expandable = true;
      rows[size_t(i)].expanded = false;
      rows[size_t(i)].label = str("Group " + std::to_string(i));
      rows[size_t(i)].range_pct = str("10%");
      rows[size_t(i)].hands_text = str("100");
      rows[size_t(i)].description = str("Group " + std::to_string(i));
    }
    vb.set_plo_table_rows(std::make_shared<slint::VectorModel<PloTableRowData>>(rows));
    std::vector<std::string> pev;
    vb.on_plo_table_row_clicked([&](int r) { pev.push_back("click:" + std::to_string(r)); });
    vb.on_plo_table_toggle_expand([&](int r) { pev.push_back("toggle:" + std::to_string(r)); });
    vb.on_plo_table_expand([&](int r) { pev.push_back("expand:" + std::to_string(r)); });
    vb.on_plo_table_collapse([&](int r) { pev.push_back("collapse:" + std::to_string(r)); });
    vb.on_plo_table_row_activated([&](int r) { pev.push_back("activate:" + std::to_string(r)); });
    vb.on_plo_table_row_hovered([&](int r) { pev.push_back("hover:" + std::to_string(r)); });
    render();
    // Header is Size.row-h + Space.xxs (~26px); row 0 starts at y ~ 626. Click row 0 label area (x=860, y=636).
    click(860, 636);
    key(slint::platform::key_codes::DownArrow);
    key(slint::platform::key_codes::RightArrow);
    key(slint::platform::key_codes::LeftArrow);
    key(slint::platform::key_codes::Return);
    auto has_p = [&](const std::string& e) { return std::find(pev.begin(), pev.end(), e) != pev.end(); };
    t.check(has_p("click:0") && has_p("expand:1") && has_p("collapse:1") && has_p("activate:1"),
            "plo HandClassTable: click row 0 + Down/Right/Left/Return -> row-clicked, expand, collapse, activate");
  }

  if (!snapshot_dir.empty()) {
    // The testbed after the interactions (filter, painted range, sorted combo table, line).
    render();
    std::filesystem::create_directories(snapshot_dir);
    const std::string file = snapshot_dir + "/testbed.png";
    if (isolver::write_png_rgba(file, frame.data(), win->size_.width, win->size_.height)) std::printf("wrote %s\n", file.c_str());
  }
  std::printf("%d of %d checks passed\n", t.checks - t.failures, t.checks);
  tb->hide();
  return t.failures ? 1 : 0;
}

// ---- GridBench (S3b): full redraws of the strategy grid -------------------------------------------------------
// Four worst-case nodes (8 actions, every class in range, different seeds) cycle on every timer tick
// (16 ms), so every frame redraws 169 cells with up to 8 bands each after an in-place update of all rows,
// as a navigation does in the browser. Measured per frame: the update (StrategyGridFeed::apply, UI thread),
// the renderer's CPU time (FemtoVG: BeforeRendering -> AfterRendering) and their sum; every 4th tick also a
// full offscreen redraw through take_snapshot() (render into a texture and read it back, so it waits for
// the GPU). The scale factor comes from --scale (SLINT_SCALE_FACTOR), 2 by default: a Retina window.
int run_gridbench(double seconds, double max_ms) {
  const std::vector<int32_t> board{card("Qs"), card("Jh"), card("2h")};
  std::vector<app::GridModel> grids;
  for (uint32_t seed : {1u, 2u, 3u, 4u}) {
    app::SampleNodeOptions o;
    o.actions = 8;
    o.seed = seed;
    o.range_share = 1.0;
    grids.push_back(app::build_grid(app::sample_node(board, o), app::GridOptions{}));
  }
  auto w = GridBench::create();
  StrategyGridFeed feed;
  feed.apply(grids[0]);
  w->set_cells(feed.cells);
  w->set_bands(feed.bands);
  w->set_descriptions(feed.descriptions);
  isolver::FrameProbe probe;
  std::string why;
  if (!probe.attach(w->window(), &why)) {
    std::fprintf(stderr, "isolver-components: gridbench: %s\n", why.c_str());
    return 1;
  }
  w->show();
  using Clock = std::chrono::steady_clock;
  std::vector<double> snapshot_ms;
  double last_update = 0;
  size_t tick = 0;
  int bands = 0, cells_in_range = 0;
  for (const auto& c : grids[1].cells) cells_in_range += c.state != app::CellState::kNotInRange;
  bands = int(grids[1].bands.size());
  const auto t_start = Clock::now();
  bool started = false;
  slint::Timer timer;
  timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [&] {
    const double el = std::chrono::duration<double>(Clock::now() - t_start).count();
    if (!started && el > 1.0) {  // the first second: the window appears and settles
      probe.start();
      started = true;
    }
    if (el > 1.0 + seconds) {
      timer.stop();
      probe.stop();
      w->hide();
      slint::quit_event_loop();
      return;
    }
    if (started && tick % 4 == 3) {
      const auto t0 = Clock::now();
      (void)w->window().take_snapshot();
      snapshot_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    const auto t0 = Clock::now();
    feed.apply(grids[++tick % grids.size()]);
    last_update = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (started) probe.note_update(last_update);
  });
  slint::run_event_loop();
  const auto st = probe.stats();
  const auto snap = isolver::FrameProbe::percentiles(snapshot_ms);
  const float scale = w->window().scale_factor();
  const auto size = w->window().size();
  std::printf("GridBench: %d of 169 classes in range, %d bands, scale factor %.2f, %u x %u physical px, %s, %s\n",
              cells_in_range, bands, double(scale), size.width, size.height, st.graphics_api.c_str(),
              st.offscreen ? "offscreen" : "on screen");
  std::fputs(isolver::FrameProbe::format(st).c_str(), stdout);
  std::printf("  %-22s n=%-5zu p50=%7.2f  p95=%7.2f  p99=%7.2f  max=%7.2f ms\n", "offscreen full redraw", snap.n,
              snap.p50, snap.p95, snap.p99, snap.max);
  const double full_p95 = st.update_ms.p95 + st.render_ms.p95;
  std::printf("  full redraw (update p95 + render CPU p95) = %.2f ms (limit %s); offscreen full redraw p95 = %.2f ms (info)\n",
              full_p95, max_ms > 0 ? (std::to_string(max_ms) + " ms").c_str() : "none", snap.p95);
  if (st.render_ms.n < 10) {
    std::fprintf(stderr, "isolver-components: gridbench: fewer than 10 frames rendered (window not composited?)\n");
    return 1;
  }
  return max_ms > 0 && full_p95 > max_ms ? 1 : 0;
}

const char* const kUsage =
    "usage: isolver-components --gallery DIR | --window SECONDS [DIR] | --test [DIR] |\n"
    "                          --gridbench SECONDS [--scale F] [--max-ms MS]\n"
    "  --gallery DIR      render every gallery page offscreen, light and dark, into\n"
    "                     DIR/gallery_p<N>_<name>_{light,dark}.png\n"
    "  --window S [DIR]   show the gallery window, flip through the pages in S seconds, then quit\n"
    "  --test [DIR]       input-path tests of the components (headless); exit 1 on a failure;\n"
    "                     with DIR, also DIR/testbed.png after the interactions\n"
    "  --gridbench S      full redraws of the strategy grid alone in a window for S seconds (scale 2 unless\n"
    "                     --scale); exit 1 when --max-ms is given and update p95 + render CPU p95 exceeds it\n";

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc >= 3 && std::strcmp(argv[1], "--gallery") == 0) return run_gallery_headless(argv[2]);
    if (argc >= 3 && std::strcmp(argv[1], "--window") == 0)
      return run_gallery_window(std::atof(argv[2]), argc >= 4 ? argv[3] : "");
    if (argc >= 2 && std::strcmp(argv[1], "--test") == 0) return run_tests(argc >= 3 ? argv[2] : "");
    if (argc >= 3 && std::strcmp(argv[1], "--gridbench") == 0) {
      std::string scale = "2";
      double max_ms = 0;
      for (int i = 3; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--scale") == 0) scale = argv[i + 1];
        else if (std::strcmp(argv[i], "--max-ms") == 0) max_ms = std::atof(argv[i + 1]);
      }
      setenv("SLINT_SCALE_FACTOR", scale.c_str(), 1);  // before the first window
      return run_gridbench(std::atof(argv[2]), max_ms);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "isolver-components: %s\n", e.what());
    return 1;
  }
  std::fputs(kUsage, stderr);
  return 2;
}
