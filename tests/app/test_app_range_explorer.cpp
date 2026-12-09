// U7: the Range Explorer (range_explorer.hpp), the graph (range_graph.hpp) and the node CSV (node_export.hpp)
// over the C7 fixtures, against brute-force sums.
#include <cmath>

#include "app/browser_model.hpp"
#include "app/filter_set.hpp"
#include "app/hand_math.hpp"
#include "app/node_export.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;

#define CHECK_STR(a, b)                                                                      \
  do {                                                                                       \
    const std::string gs_a_ = (a), gs_b_ = (b);                                              \
    if (gs_a_ != gs_b_) ::gs::test::report(__FILE__, __LINE__, "CHECK_STR(" #a "): \"" + gs_a_ + "\" vs \"" + gs_b_ + "\""); \
  } while (0)
namespace api = gs::api;

namespace {

api::NodeView cat_node() {
  api::NodeView n = test::load_nav("nav_X_B18_C_D8d").node;
  const api::NodeView c = test::load_nav("v02_nav_categories_X_B18_C_D8d").node;
  n.made_category = c.made_category;
  n.draw_flags = c.draw_flags;
  return n;
}

const ExplorerGroup* group(const RangeExplorer& x, const std::string& id) {
  for (const auto& g : x.groups)
    if (g.id == id) return &g;
  return nullptr;
}
const ExplorerRow* row(const RangeExplorer& x, const std::string& id) {
  for (const auto& g : x.groups)
    for (const auto& r : g.rows)
      if (r.id == id) return &r;
  return nullptr;
}

double seat_combos(const api::NodeView& n, int s, const std::vector<uint8_t>* mask = nullptr) {
  const float* reach = hand_row(n.reach, s);
  double t = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (present_at(n, s, c) && reach[c] > 0 && (!mask || (*mask)[size_t(c)])) t += reach[c];
  return t;
}

}  // namespace

TEST(app_explorer_groups_and_sums) {
  const api::NodeView n = cat_node();
  ExplorerInput in;
  const RangeExplorer x = range_explorer(&n, in);
  CHECK(x.empty_text.empty());
  CHECK_EQ(x.seat_names.size(), size_t(2));
  CHECK(group(x, "made") && group(x, "draw") && group(x, "eq") && group(x, "ev"));
  CHECK(!group(x, "custom"));
  CHECK_STR(x.groups[0].id, std::string("made"));
  // Every combo with a category is in one made row and one draw row: each group sums to the seat's combos.
  for (int s = 0; s < 2; ++s) {
    const double total = seat_combos(n, s);
    for (const char* g : {"made", "draw", "eq", "ev"}) {
      double sum = 0, share = 0;
      for (const auto& r : group(x, g)->rows) {
        sum += r.seats[size_t(s)].combos;
        share += r.seats[size_t(s)].share;
      }
      CHECK_NEAR(sum, total, 1e-6 * total + 1e-6);
      CHECK_NEAR(share, 1.0, 1e-9);
    }
    CHECK_STR(x.footer[size_t(s)], std::string("-"));
  }
  // The made rows are strongest first; the bucket rows high to low.
  CHECK_STR(group(x, "eq")->rows.front().label, std::string("Equity 75+"));
  CHECK_STR(group(x, "eq")->rows.back().label, std::string("Equity 25-"));
  // The acting seat's bar is split by action, its segments cover the bar.
  bool any_split = false;
  for (const auto& g : x.groups)
    for (const auto& r : g.rows)
      for (int s = 0; s < 2; ++s) {
        const ExplorerCell& c = r.seats[size_t(s)];
        CHECK(c.split == (s == x.actor && c.combos > 1e-12));
        if (c.split) {
          any_split = true;
          CHECK(!c.segments.empty());
          CHECK_NEAR(c.segments.front().x0, 0.0, 1e-6);
          CHECK_NEAR(c.segments.back().x1, 1.0, 1e-6);
        }
        CHECK(c.bar >= 0 && c.bar <= 1.0f);
      }
  CHECK(any_split);
  // Without categories the made and draw groups are left out.
  const api::NodeView plain = test::load_nav("nav_X_B18_C_D8d").node;
  const RangeExplorer y = range_explorer(&plain, in);
  CHECK(!group(y, "made") && !group(y, "draw") && group(y, "eq"));
  CHECK_STR(range_explorer(nullptr, in).empty_text, std::string("No node"));
}

TEST(app_explorer_filtered_counts) {
  const api::NodeView n = cat_node();
  FilterSet fs = toggled_pick({}, "made:top_pair", false);
  const HandFilter h = HandFilter::compile(fs, {});
  ExplorerInput in;
  in.filter = &h;
  in.state = &fs;
  const RangeExplorer x = range_explorer(&n, in);
  const ExplorerInput none;
  const RangeExplorer base = range_explorer(&n, none);
  CHECK(x.filtered);
  CHECK_EQ(row(x, "made:top_pair")->pick, 1);
  // Visibility from the unfiltered range: the same rows; rows outside the selection read 0.0c.
  CHECK_EQ(x.row_count(), base.row_count());
  for (int s = 0; s < 2; ++s) {
    const std::vector<uint8_t> m = h.mask(n, s);
    const double counted = seat_combos(n, s, &m);
    for (const auto& r : group(x, "made")->rows)
      if (r.id != "made:top_pair") CHECK_NEAR(r.seats[size_t(s)].combos, 0.0, 1e-12);
    CHECK_NEAR(row(x, "made:top_pair")->seats[size_t(s)].combos, counted, 1e-6);
    double draws = 0;
    for (const auto& r : group(x, "draw")->rows) draws += r.seats[size_t(s)].combos;
    CHECK_NEAR(draws, counted, 1e-6);  // the other groups show the selection's composition
    CHECK(x.footer[size_t(s)].find("c (") != std::string::npos);
  }
  // Bars scale to the largest counted row.
  float mx = 0;
  for (const auto& g : x.groups)
    for (const auto& r : g.rows) mx = std::max(mx, r.seats[0].bar);
  CHECK_NEAR(mx, 1.0, 1e-6);
  // Full bars: every non-empty bar is full.
  in.settings.full_bars = true;
  for (const auto& g : range_explorer(&n, in).groups)
    for (const auto& r : g.rows)
      for (const auto& c : r.seats) CHECK(c.bar == (c.combos > 1e-9 ? 1.0f : 0.0f));
  // Percent: the text is the share.
  in.settings.percent = true;
  CHECK(row(range_explorer(&n, in), "made:top_pair")->seats[0].text == "100.0%");
}

TEST(app_explorer_action_weights) {
  const api::NodeView n = cat_node();
  CHECK(n.header.actor >= 0);
  const std::vector<double> w = action_weights(n, n.header.actor, {0});
  ExplorerInput in;
  in.action_weights = &w;
  const RangeExplorer x = range_explorer(&n, in);
  CHECK(x.weighted);
  const float* reach = hand_row(n.reach, n.header.actor);
  double expect = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (present_at(n, n.header.actor, c) && reach[c] > 0) expect += reach[c] * w[size_t(c)];
  double sum = 0;
  for (const auto& r : group(x, "made")->rows) {
    sum += r.seats[size_t(n.header.actor)].combos;
    CHECK(r.seats[size_t(1 - n.header.actor)].blank);
    CHECK(r.seats[size_t(1 - n.header.actor)].text.empty());
  }
  CHECK_NEAR(sum, expect, 1e-6);
}

TEST(app_explorer_custom_and_masks) {
  const api::NodeView n = cat_node();
  ExplorerInput in;
  in.settings.custom = {{"TRASH", "(nothing) && (no_draw)"}, {"Broken", "top_pair &&"}};
  const RangeExplorer x = range_explorer(&n, in);
  CHECK(group(x, "custom"));
  CHECK_EQ(group(x, "custom")->rows.size(), size_t(2));  // custom rows always show
  CHECK(row(x, "custom:Broken")->tip.find("(") != std::string::npos);
  const std::vector<uint8_t> m = explorer_row_mask(n, 0, "custom:TRASH", in.settings.custom);
  CHECK_NEAR(row(x, "custom:TRASH")->seats[0].combos, seat_combos(n, 0, &m), 1e-6);
  CHECK(explorer_row_mask(n, 0, "made:nope", {}).empty());
  CHECK(parse_edges("75, 25 ,50,50").value() == std::vector<double>({25, 50, 75}));
  CHECK(!parse_edges("25, x").has_value());
  CHECK_STR(edges_text({25, 50, 12.5}), std::string("25, 50, 12.5"));
}

TEST(app_graph_curves) {
  const api::NodeView n = test::load_nav("nav_X_B18_C_D8d").node;
  GraphInput in;
  in.settings.ev = true;
  const RangeGraph g = range_graph(&n, in);
  CHECK(g.note.empty());
  CHECK_EQ(g.series.size(), size_t(4));
  CHECK_EQ(g.legend.size(), size_t(4));
  CHECK_EQ(g.series[0].seat, 1);  // in position first
  CHECK(!g.series[0].ev && g.series[1].ev);
  for (const auto& s : g.series) {
    CHECK(!s.line.empty());
    CHECK(!s.thin);
    CHECK_EQ(size_t(s.mark_count), s.xs.size());
    double w = 0;
    for (size_t i = 0; i < s.xs.size(); ++i) {
      w += s.ws[i];
      if (i) CHECK(s.ys[i] >= s.ys[i - 1]);
      if (i) CHECK(s.xs[i] > s.xs[i - 1]);
    }
    CHECK_NEAR(w, 1.0, 1e-9);
    if (!s.ev) {
      // The area under the equity curve is the seat's matchup-weighted equity.
      double area = 0;
      for (size_t i = 0; i < s.xs.size(); ++i) area += s.ws[i] * s.ys[i];
      CHECK_NEAR(area / 100.0, n.seat_equity[size_t(s.seat)], 2e-3);
    }
  }
  CHECK(g.legend[0].text.starts_with("IP EQ: "));
  CHECK(g.y_max >= 100 && std::fmod(g.y_max, 25.0) == 0);
  // Narrow plots tick every 25.
  in.plot_width = 200;
  CHECK_EQ(range_graph(&n, in).x_ticks.size(), size_t(5));
  in.plot_width = 400;
  CHECK_EQ(range_graph(&n, in).x_ticks.size(), size_t(11));
  // Hiding a seat drops its curves.
  in.settings.hidden_seats = {1};
  CHECK_EQ(range_graph(&n, in).series.size(), size_t(2));
  // EV far above the pot: the axis grows in coarser steps, never more than 13 ticks.
  api::NodeView big = n;
  for (float& v : big.ev) v *= 300.0f;
  const RangeGraph b = range_graph(&big, in);
  CHECK(b.y_max > 100 && b.y_ticks.size() <= 13 && b.y_ticks.size() >= 3);
  double top = 0;
  for (const auto& s : b.series)
    for (const double y : s.ys) top = std::max(top, y);
  CHECK(b.y_max >= top);
}

TEST(app_graph_markers) {
  const api::NodeView n = cat_node();
  FilterSet fs = toggled_pick({}, "made:top_pair", false);
  const HandFilter h = HandFilter::compile(fs, {});
  std::vector<std::vector<uint8_t>> masks = {h.mask(n, 0), h.mask(n, 1)};
  GraphInput in;
  in.filter = &masks;
  RangeGraph g = range_graph(&n, in);
  for (const auto& s : g.series) {
    CHECK(s.thin);
    int expect = 0;
    const float* reach = hand_row(n.reach, s.seat);
    for (int c = 0; c < kNumCombos; ++c) expect += present_at(n, s.seat, c) && reach[c] > 0 && masks[size_t(s.seat)][size_t(c)];
    CHECK_EQ(s.mark_count, expect);
  }
  // An action selection: radii follow the frequency on the actor's curve only.
  const std::vector<double> w = action_weights(n, n.header.actor, {0});
  GraphInput a;
  a.action_weights = &w;
  g = range_graph(&n, a);
  for (const auto& s : g.series) {
    if (s.seat != n.header.actor) CHECK_EQ(s.mark_count, 0);
    double mx = 0;
    for (const double r : s.mark_radius) mx = std::max(mx, r);
    if (s.seat == n.header.actor) CHECK(mx > 0);
  }
  // Hover marks.
  std::vector<std::vector<uint8_t>> hover = {explorer_row_mask(n, 0, "made:top_pair", {}),
                                             explorer_row_mask(n, 1, "made:top_pair", {})};
  GraphInput hv;
  hv.hover = &hover;
  g = range_graph(&n, hv);
  int marked = 0;
  for (const auto& s : g.series) marked += s.hover_count;
  CHECK(marked > 0);
  // No equity: the note.
  const api::NodeView noeq = test::load_nav("v02_nav_categories_X_B18_C_D8d").node;
  CHECK_STR(range_graph(&noeq, GraphInput{}).note, std::string("No equity at this node"));
}

TEST(app_graph_readout) {
  const api::NodeView n = test::load_nav("nav_X_B18_C_D8d").node;
  NumberFormat f;
  CHECK(value_readout(&n, ViewMode::kEquity, 0, f).starts_with("OOP Equity: "));
  CHECK(value_readout(&n, ViewMode::kEv, 1, f).starts_with("IP EV: "));
  CHECK(value_readout(&n, ViewMode::kRange, 0, f).find(" combos · ") != std::string::npos);
  CHECK(value_readout(&n, ViewMode::kStrategy, 0, f).empty());
}

TEST(app_node_csv) {
  const api::NodeView n = cat_node();
  FilterSet fs = toggled_pick({}, "made:top_pair", false);
  const HandFilter h = HandFilter::compile(fs, {});
  const std::string csv = node_csv(n, &h, NumberFormat{});
  int lines = 0, header = 0;
  for (size_t a = 0; a < csv.size();) {
    const size_t e = csv.find('\n', a);
    if (csv[a] == '#') ++header;
    ++lines;
    a = e + 1;
  }
  CHECK_EQ(header, 4);
  CHECK_EQ(lines - header - 1, node_csv_rows(n));
  CHECK(csv.find("seat,combo,class,reach,matchups,freq ") != std::string::npos);
  CHECK(csv.find(",top_pair,") != std::string::npos);
}

TEST(app_browser_fields_u7) {
  // Categories in every mode (the explorer's rows, the filter); the panels' extra fields on top.
  const uint32_t f = BrowserModel::fields_for(ViewMode::kStrategy);
  CHECK((f & api::kCategories) != 0);
  CHECK((f & api::kEquity) == 0);
  CHECK((BrowserModel::fields_for(ViewMode::kStrategy, api::kEquity) & api::kEquity) != 0);
  // A filter on equity asks for it.
  FilterSet fs;
  fs.typed = "eq > 50";
  CHECK((HandFilter::compile(fs, {}).fields() & api::kEquity) != 0);
  fs.typed = "top_pair";
  CHECK((HandFilter::compile(fs, {}).fields() & api::kEquity) == 0);
}

namespace {

// The node as a chance node: no actor, no actions (the explorer and the graph on the pre-deal board).
api::NodeView chance_node() {
  api::NodeView n = cat_node();
  n.header.actor = -1;
  n.header.actions.clear();
  n.strategy.clear();
  n.action_ev.clear();
  return n;
}

// A synthetic third seat (a copy of seat 0's rows): the panels' list form and seat order.
api::NodeView three_seat_node() {
  api::NodeView n = cat_node();
  auto add = [](auto& v) {
    if (v.size() == 2 * size_t(kNumCombos)) v.insert(v.end(), v.begin(), v.begin() + kNumCombos);
  };
  add(n.present);
  add(n.reach);
  add(n.ev);
  add(n.equity);
  add(n.eqr);
  add(n.matchups);
  auto add1 = [](auto& v) {
    if (v.size() == 2) v.push_back(v.front());
  };
  add1(n.seat_combos);
  add1(n.seat_equity);
  add1(n.seat_ev);
  add1(n.seat_eqr);
  api::Seat s = n.seats.front();
  s.role = "S3";
  s.id = "S3";
  n.seats.push_back(s);
  n.live_seats = {0, 1, 2};  // UA1: all three still in (two live seats would show only those two)
  return n;
}

}  // namespace

TEST(app_explorer_chance_node) {
  const api::NodeView n = chance_node();
  const RangeExplorer x = range_explorer(&n, ExplorerInput{});
  CHECK_EQ(x.actor, -1);
  CHECK(!x.groups.empty());
  for (const auto& g : x.groups)
    for (const auto& r : g.rows) {
      CHECK_EQ(r.seats.size(), size_t(2));
      for (const auto& c : r.seats) CHECK(!c.split && c.segments.empty() && !c.blank);
    }
  // Both curves, no action markers; the action boxes are empty.
  const RangeGraph g = range_graph(&n, GraphInput{});
  CHECK_EQ(g.series.size(), size_t(2));
  CHECK(g.note.empty());
  CHECK(action_chips(n, GridOptions{}).empty());
}

TEST(app_explorer_three_seats) {
  const api::NodeView n = three_seat_node();
  FilterSet fs = toggled_pick({}, "made:top_pair", false);
  const HandFilter h = HandFilter::compile(fs, {});
  ExplorerInput in;
  in.filter = &h;
  in.state = &fs;
  const RangeExplorer x = range_explorer(&n, in);
  CHECK_EQ(x.seat_names.size(), size_t(3));
  CHECK_EQ(x.footer.size(), size_t(3));
  CHECK(x.footer_line.starts_with("Filtered   OOP: "));
  CHECK(x.footer_line.find("   S3: ") != std::string::npos);
  for (const auto& g : x.groups)
    for (const auto& r : g.rows) CHECK_EQ(r.seats.size(), size_t(3));
  // Seat 2 is a copy of seat 0: the same counts.
  const ExplorerRow* tp = row(x, "made:top_pair");
  CHECK(tp != nullptr);
  if (tp) CHECK_NEAR(tp->seats[2].combos, tp->seats[0].combos, 1e-9);
  // The graph: one curve per seat, the last seat first; tones run past the two-seat palette (the UI wraps).
  const RangeGraph g = range_graph(&n, GraphInput{});
  CHECK_EQ(g.series.size(), size_t(3));
  CHECK_EQ(g.seats.size(), size_t(3));
  if (g.series.size() == 3) {
    CHECK_EQ(g.series[0].seat, 2);
    CHECK_EQ(g.series[2].seat, 0);
    CHECK_EQ(g.series[0].tone, 4);
  }
}

TEST(app_explorer_footer_line) {
  const api::NodeView n = cat_node();
  CHECK_STR(range_explorer(&n, ExplorerInput{}).footer_line, std::string("OOP: -   Filtered   IP: -"));
  FilterSet fs = toggled_pick({}, "made:top_pair", false);
  const HandFilter h = HandFilter::compile(fs, {});
  ExplorerInput in;
  in.filter = &h;
  const RangeExplorer x = range_explorer(&n, in);
  CHECK_STR(x.footer_line, "OOP: " + x.footer[0] + "   Filtered   IP: " + x.footer[1]);
}

TEST(app_graph_hover_only) {
  // set_graph_hover re-marks a graph exactly as range_graph does with the hover in its input.
  const api::NodeView n = cat_node();
  std::vector<std::vector<uint8_t>> hover = {explorer_row_mask(n, 0, "made:top_pair", {}),
                                             explorer_row_mask(n, 1, "made:top_pair", {})};
  GraphInput hv;
  hv.hover = &hover;
  const RangeGraph want = range_graph(&n, hv);
  RangeGraph g = range_graph(&n, GraphInput{});
  for (const auto& s : g.series) CHECK(s.hover.empty() && s.hover_count == 0);
  set_graph_hover(g, &hover);
  CHECK(g == want);
  set_graph_hover(g, nullptr);
  CHECK(g == range_graph(&n, GraphInput{}));
}

TEST(app_graph_y_steps) {
  // Above 100: 25, 50, 100, 250, 500, 1000, 2500, … so at most 13 ticks.
  const api::NodeView base = test::load_nav("nav_X_B18_C_D8d").node;
  GraphInput in;
  in.settings.equity = false;
  in.settings.ev = true;
  double top0 = 0;
  for (const auto& s : range_graph(&base, in).series)
    for (const double y : s.ys) top0 = std::max(top0, y);
  CHECK(top0 > 0);
  for (const double want : {300.0, 600.0, 1200.0, 2400.0, 5000.0, 12000.0}) {
    api::NodeView n = base;
    for (float& v : n.ev) v *= float(want / top0);
    const RangeGraph g = range_graph(&n, in);
    CHECK(g.y_ticks.size() <= 13 && g.y_ticks.size() >= 3);
    const double step = g.y_max / double(g.y_ticks.size() - 1);
    bool known = false;
    for (const double s : {25.0, 50.0, 100.0, 250.0, 500.0, 1000.0, 2500.0}) known = known || std::abs(step - s) < 1e-6;
    CHECK(known);
  }
}

TEST(app_action_chips_real_frequency) {
  // U15 (E2b + U7-b7): real (matchup-weighted) frequency is computed for both the whole range and any
  // filtered or action-weighted subrange.
  const api::NodeView n = cat_node();
  const auto all = action_chips(n, GridOptions{});
  CHECK(!all.empty());
  double all_real_sum = 0;
  for (const auto& c : all) {
    CHECK(c.freq_real.has_value());
    all_real_sum += *c.freq_real;
  }
  CHECK_NEAR(all_real_sum, 1.0, 1e-4);

  const std::vector<uint8_t> mask = explorer_row_mask(n, n.header.actor, "made:top_pair", {});
  const auto filt = action_chips(n, GridOptions{}, &mask);
  double filt_real_sum = 0;
  for (const auto& c : filt) {
    CHECK(c.freq_real.has_value());
    filt_real_sum += *c.freq_real;
  }
  CHECK_NEAR(filt_real_sum, 1.0, 1e-4);

  const std::vector<double> w = action_weights(n, n.header.actor, {0});
  const auto wt = action_chips(n, GridOptions{}, nullptr, &w);
  double wt_real_sum = 0;
  for (const auto& c : wt) {
    CHECK(c.freq_real.has_value());
    wt_real_sum += *c.freq_real;
  }
  CHECK_NEAR(wt_real_sum, 1.0, 1e-4);
}
