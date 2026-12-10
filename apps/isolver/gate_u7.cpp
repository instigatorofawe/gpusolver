// U7: the gate's graph and Range Explorer checks (iSolver --gate; docs/design/ui_u7.md §3.2). Driven through the
// window's input path where the control is a plain Slint element (row clicks and right clicks, the action
// boxes, the suit chips, row hover), through the field's callback for typed expressions, and through the
// catalog for menu items (⇧⌘X, ⇧⌘E with a scripted save dialog). Its step set (gate_steps.hpp) runs after the
// browser follow-up steps, on the solved first document A.
#include "gate_steps.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/view_state.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "file_dialog.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

void press(slint::Window& w, float x, float y, slint::PointerEventButton b) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, b);
  w.dispatch_pointer_release_event(p, b);
}

struct U7 {
  GateHooks h;
  Document* A = nullptr;
  std::string row_id, neg_id;  // the rows clicked
  std::string hover_id;        // a draw row the filter leaves hands in (the hover preview)
  std::string boxes_before;    // the action boxes before the hover
  int row_slot = -1, neg_slot = -1;
  float row_h = 0;             // a two-sided row's height
  float field_y = 0;           // the filter field's top before the syntax help opens
  std::shared_ptr<slint::Model<ExplorerRowData>> rows_before;
  std::shared_ptr<slint::Model<slint::SharedString>> seats_before;
  std::vector<gs::app::GridCell> cells_before;
  fs::path csv;
  gs::app::Settings settings_before;
  std::unique_ptr<FileDialogs> dialogs_before;
  bool ok = true;
  std::string why;

  slint::Window& win() { return A->window()->window(); }
  const ViewsBridge& vb() { return A->window()->global<ViewsBridge>(); }
  BrowserViews& views() { return A->views(); }
  ViewsProbeRect probe(int slot) { return views_probe(vb(), slot); }
  bool loading() { return A->browser().loading() || !A->browser().snapshot(); }
  const gs::app::FilterSet& filter() { return A->browser().view().filter; }
  // The action boxes as text (labels, frequencies, combos).
  std::string boxes() {
    std::string t;
    const auto m = vb().get_actions();
    for (size_t i = 0; m && i < m->row_count(); ++i)
      if (const auto c = m->row_data(i))
        t += std::string(c->label) + "|" + std::string(c->freq_text) + "|" + std::string(c->combos_text) + ";";
    return t;
  }
  void need(bool c, const std::string& what) {
    if (!c) {
      ok = false;
      why += (why.empty() ? "" : "; ") + what;
    }
  }
  void start() {
    ok = true;
    why.clear();
  }
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  // The flattened explorer row index of `id` (the probe slot order), -1 when absent or past the probes.
  int row_index(const std::string& id) {
    int i = 0;
    for (const auto& g : views().explorer().groups)
      for (const auto& r : g.rows) {
        if (r.id == id) return i < views_slot::kExplorerRowProbes ? i : -1;
        ++i;
      }
    return -1;
  }
  const gs::app::ExplorerRow* row(const std::string& id) {
    for (const auto& g : views().explorer().groups)
      for (const auto& r : g.rows)
        if (r.id == id) return &r;
    return nullptr;
  }
};

}  // namespace

void add_u7_steps(const GateHooks& hooks) {
  auto u = std::make_shared<U7>();
  u->h = hooks;
  u->A = hooks.doc;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  add("u7-start", [u] {
    u->h.clear_events();
    u->A->command("view.tab.browser");
    u->A->command("nav.root");
    u->A->command("browser.escape");  // no pin / selection / filters left from earlier steps
    u->A->command("filter.clear");
    u->A->command("analysis.range_explorer");  // the earlier steps left the Combos tab showing
    return true;
  }, 60);
  // Layout: the explorer is the default tab, the graph in the middle column, the fields the panels need.
  add("u7-layout", [u] {
    if (u->loading() || u->h.waited() < 2) return false;
    u->start();
    const auto* s = u->A->browser().snapshot();
    const auto& v = u->vb();
    const auto& x = u->views().explorer();
    const auto& g = u->views().graph();
    u->need(u->h.saw("command:analysis.range_explorer") && v.get_dock_tab() == gs::app::kDockRangeExplorerTab,
            "⇧⌘X shows the Range Explorer tab");
    u->need(u->probe(views_slot::kExplorer).valid() && u->probe(views_slot::kGraph).valid() &&
                u->probe(views_slot::kFilterField).valid(), "explorer, graph and field on screen");
    u->need(!x.groups.empty() && x.groups.front().id == "made" && x.groups.front().title == "Made hands",
            "made hands first");
    u->need(x.seat_names.size() == s->node().seats.size(), "one column per seat");
    u->need(g.series.size() == s->node().seats.size() && !g.series.empty() && g.series.front().seat == 1 &&
                !g.legend.empty() && g.legend.front().text.starts_with(g.seats[1].name + " EQ: "),
            "an Equity curve per seat, the in-position seat first");
    u->need((s->fields & gs::api::kCategories) && (s->fields & gs::api::kEquity), "categories and equity asked for");
    u->need(u->probe(views_slot::kExplorerRow0).valid(), "rows on screen");
    u->need(std::string(v.get_explorer_footer()).find(": -") != std::string::npos, "footer '-' without a filter");
    u->h.record("u7-layout", u->ok,
                u->verdict(std::to_string(x.row_count()) + " rows in " + std::to_string(x.groups.size()) +
                           " groups, " + std::to_string(g.series.size()) + " curves, legend '" +
                           (g.legend.empty() ? "" : g.legend.front().text) + "'"));
    u->h.shot(u->win(), "u7_layout.png");
    {
      // The panels' cost on the UI thread (one measurement; ui_u7.md §0): the explorer and the graph models.
      const auto t0 = std::chrono::steady_clock::now();
      constexpr int kRuns = 20;
      for (int i = 0; i < kRuns; ++i) (void)gs::app::range_explorer(&s->node(), gs::app::ExplorerInput{});
      const auto t1 = std::chrono::steady_clock::now();
      gs::app::GraphInput gi;
      gi.settings.ev = true;
      for (int i = 0; i < kRuns; ++i) (void)gs::app::range_graph(&s->node(), gi);
      const auto t2 = std::chrono::steady_clock::now();
      auto us = [](auto d) { return std::to_string(int(std::chrono::duration<double, std::micro>(d).count() / kRuns)); };
      u->h.info("u7-cost", "range_explorer " + us(t1 - t0) + " µs, range_graph (Equity + EV, 4 curves) " +
                               us(t2 - t1) + " µs per call at the root");
    }
    return true;
  });
  // Without a filter, hovering the first row previews its strategy in the action boxes.
  add("u7-row-preview", [u] {
    const auto r = u->probe(views_slot::kExplorerRow0);
    u->boxes_before = u->boxes();
    if (r.valid()) u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{r.cx(), r.cy()}));
    return true;
  });
  add("u7-row-preview-check", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    const std::string hovered = u->views().hovered_row();
    const std::string during = u->boxes();
    u->need(!hovered.empty() && during != u->boxes_before, "the action boxes show the hovered row's strategy");
    const auto g = u->vb().get_geometry().grid;
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{g.x + 2, g.y + 2}));
    u->h.record("u7-row-preview", u->ok, u->verdict("hover " + hovered + ": boxes '" + u->boxes_before + "' -> '" + during + "'"));
    return true;
  });
  add("u7-row-preview-end", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    u->need(u->views().hovered_row().empty() && u->boxes() == u->boxes_before, "the boxes return");
    if (!u->ok) u->h.record("u7-row-preview-end", false, u->verdict("pointer off the explorer"));
    return true;
  });
  // A click selects a row (green outline), a right click excludes one (red): AND across groups.
  add("u7-row-click", [u] {
    u->start();
    u->cells_before = u->A->browser().snapshot()->grid.cells;
    // The strongest made row both seats hold, and a draw row to exclude.
    for (const auto& g : u->views().explorer().groups)
      for (const auto& r : g.rows) {
        const bool both = r.seats.size() >= 2 && r.seats[0].combos > 0 && r.seats[1].combos > 0;
        if (g.id == "made" && u->row_id.empty() && both && u->row_index(r.id) >= 0) u->row_id = r.id;
        if (g.id == "draw" && u->neg_id.empty() && r.seats[0].combos > 0 && u->row_index(r.id) >= 0) u->neg_id = r.id;
      }
    u->row_slot = views_slot::kExplorerRow0 + u->row_index(u->row_id);
    const auto r = u->probe(u->row_slot);
    if (u->row_id.empty() || !r.valid()) {
      u->h.record("u7-row-filter", false, "no made row on screen to click");
      return true;
    }
    u->h.clear_events();
    press(u->win(), r.cx(), r.cy(), slint::PointerEventButton::Left);
    return true;
  });
  add("u7-row-right-click", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->neg_slot = views_slot::kExplorerRow0 + u->row_index(u->neg_id);
    const auto r = u->probe(u->neg_slot);
    if (!u->neg_id.empty() && r.valid()) press(u->win(), r.cx(), r.cy(), slint::PointerEventButton::Right);
    return true;
  });
  add("u7-row-filter", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    const auto& f = u->filter();
    const auto* s = u->A->browser().snapshot();
    const std::string key = u->row_id.substr(u->row_id.find(':') + 1);
    const std::string nkey = u->neg_id.substr(u->neg_id.find(':') + 1);
    const std::string want = "(" + key + ") && (!" + nkey + ")";
    u->need(u->h.saw("command:explorer.row:" + u->row_id) && u->h.saw("command:explorer.row_not:" + u->neg_id),
            "both clicks reached the explorer");
    u->need(gs::app::filter_expression(f) == want, "expression '" + gs::app::filter_expression(f) + "'");
    u->need(std::string(u->vb().get_filter_text()) == want, "the field shows it");
    const auto* a = u->row(u->row_id);
    const auto* b = u->row(u->neg_id);
    u->need(a && a->pick == 1 && b && b->pick == 2, "green and red outlines");
    // The other made rows read 0 under the filter; the footer counts it.
    bool zeros = true;
    for (const auto& g : u->views().explorer().groups)
      if (g.id == "made")
        for (const auto& r : g.rows)
          if (r.id != u->row_id)
            for (const auto& c : r.seats) zeros = zeros && c.combos < 1e-9;
    u->need(zeros, "rows outside the selection read 0.0c");
    u->need(std::string(u->vb().get_explorer_footer()).find(": -") == std::string::npos, "footer counts");
    // The grid: classes the filter empties draw as out of range.
    int filtered = 0;
    for (size_t i = 0; i < s->grid.cells.size(); ++i) filtered += s->grid.cells[i].filtered;
    u->need(filtered > 0, "filtered cells in the grid");
    // The graph: thin curves, markers on the passing combos only.
    bool thin = !u->views().graph().series.empty();
    int marks = 0;
    for (const auto& x : u->views().graph().series) {
      thin = thin && x.thin;
      marks += x.mark_count;
    }
    u->need(thin && marks > 0, "thin curves with the filter's markers");
    u->h.record("u7-row-filter", u->ok,
                u->verdict("click " + u->row_id + ", right-click " + u->neg_id + " -> '" + want + "', " +
                           std::to_string(filtered) + " grid classes filtered out, " + std::to_string(marks) +
                           " markers; footer '" + std::string(u->vb().get_explorer_footer()) + "'"));
    u->h.shot(u->win(), "u7_row_filter.png");
    // Emptying the field clears the row picks too (R8: the field shows the active filter).
    u->views().filter_edited("");
    return true;
  });
  add("u7-field-clear", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    const auto* s = u->A->browser().snapshot();
    u->need(u->filter().picks.empty() && u->filter().empty(), "no picks left");
    const auto* a = u->row(u->row_id);
    u->need(a && a->pick == 0, "no outline");
    int filtered = 0;
    for (const auto& c : s->grid.cells) filtered += c.filtered;
    u->need(filtered == 0, "the grid unfiltered");
    u->need(std::string(u->vb().get_explorer_footer()).find(": -") != std::string::npos, "footer '-'");
    u->h.record("u7-field-clear", u->ok, u->verdict("an empty field after row clicks -> no filter"));
    // The clicks again, for the hover steps.
    u->A->command("explorer.row:" + u->row_id);
    u->A->command("explorer.row_not:" + u->neg_id);
    return true;
  });
  // Hovering a row previews it: the graph marks its combos (with the filter), the boxes show its strategy.
  add("u7-row-hover", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    // A draw row other than the excluded one that keeps hands under the filter, on screen (above the footer
    // and the field: the list scrolls, and the fonts differ per platform).
    const auto& x = u->views().explorer();
    const float bottom = u->probe(views_slot::kFilterField).y - u->probe(u->row_slot).h;
    for (const auto& g : x.groups)
      for (const auto& r : g.rows) {
        double any = 0;
        for (const auto& c : r.seats) any += c.combos;
        const int i = u->row_index(r.id);
        if (g.id == "draw" && u->hover_id.empty() && r.id != u->neg_id && any > 0 && i >= 0 &&
            u->probe(views_slot::kExplorerRow0 + i).cy() < bottom)
          u->hover_id = r.id;
      }
    // Linux fonts push the draw rows below the field: scroll the list until one is on screen.
    if (u->hover_id.empty() && u->h.waited() < 8) {
      for (const auto& g : x.groups)
        for (const auto& r : g.rows) {
          double any = 0;
          for (const auto& c : r.seats) any += c.combos;
          const int i = u->row_index(r.id);
          if (g.id != "draw" || r.id == u->neg_id || any <= 0 || i < 0) continue;
          const auto rr = u->probe(views_slot::kExplorerRow0 + i);
          const auto top = u->probe(u->row_slot);
          if (!rr.valid() || !top.valid()) continue;
          const float mid = (top.cy() + bottom) / 2;
          u->win().dispatch_pointer_scroll_event(slint::LogicalPosition(slint::Point<float>{top.cx(), mid}), 0,
                                                 mid - rr.cy());
          return false;  // look again once the list has moved
        }
    }
    if (const auto r0 = u->probe(u->row_slot); r0.valid()) u->row_h = r0.h;
    const auto r = u->probe(views_slot::kExplorerRow0 + std::max(0, u->row_index(u->hover_id)));
    if (u->hover_id.empty() || !r.valid()) return true;
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{r.cx(), r.cy()}));
    return true;
  });
  add("u7-row-hover-check", [u] {
    if (u->h.waited() < 1) return false;
    // The list may still be laying out after the clicks (Xvfb): move onto the row's current rectangle again.
    if (!u->hover_id.empty() && u->views().hovered_row() != u->hover_id && u->h.waited() < 8) {
      const auto r = u->probe(views_slot::kExplorerRow0 + std::max(0, u->row_index(u->hover_id)));
      if (r.valid()) u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{r.cx(), r.cy()}));
      return false;
    }
    u->start();
    const std::string hovered = u->views().hovered_row();
    int marked = 0;
    for (const auto& x : u->views().graph().series) marked += x.hover_count;
    u->need(!u->hover_id.empty() && hovered == u->hover_id, "the draw row (" + u->hover_id + ") is hovered");
    u->need(marked > 0, "its combos marked on the graph");
    u->h.shot(u->win(), "u7_row_hover.png");
    // Hover the selected row: its combos are the filter's, so the graph marks them. Scroll the list back to the
    // top first (the step above may have scrolled it).
    if (const auto hr = u->probe(views_slot::kExplorerRow0 + std::max(0, u->row_index(u->hover_id))); hr.valid())
      u->win().dispatch_pointer_scroll_event(slint::LogicalPosition(slint::Point<float>{hr.cx(), hr.cy()}), 0, 20000);
    const auto sel = u->probe(u->row_slot);
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{sel.cx(), sel.cy()}));
    u->h.record("u7-row-hover", u->ok,
                u->verdict("hover " + hovered + " -> " + std::to_string(marked) + " combos marked on the graph"));
    return true;
  });
  add("u7-row-hover-selected", [u] {
    if (u->h.waited() < 1) return false;
    if (u->views().hovered_row() != u->row_id && u->h.waited() < 8) {  // the list was still moving back
      const auto sel = u->probe(u->row_slot);
      if (sel.valid())
        u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{sel.cx(), sel.cy()}));
      return false;
    }
    u->start();
    int marked = 0;
    for (const auto& x : u->views().graph().series) marked += x.hover_count;
    const std::string hovered = u->views().hovered_row();
    u->need(hovered == u->row_id && marked > 0, "the selected row's combos marked");
    // Away from the explorer: the preview ends.
    const auto g = u->vb().get_geometry().grid;
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{g.x + 2, g.y + 2}));
    u->h.record("u7-row-hover-selected", u->ok,
                u->verdict("hover " + hovered + " (selected) -> " + std::to_string(marked) + " marked"));
    return true;
  });
  // The graph's side boxes: EV adds a curve per seat, a seat box removes that seat's curves.
  add("u7-graph-boxes", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    const size_t eq = u->views().graph().series.size();
    u->A->command("graph.ev");
    const auto& g = u->views().graph();
    int evs = 0;
    for (const auto& l : g.legend) evs += l.text.find(" EV: ") != std::string::npos;
    u->need(g.ev && g.series.size() == 2 * eq && evs == int(eq), "EV adds a curve per seat");
    u->need(g.y_max >= 100 && g.y_ticks.size() <= 13, "the y axis holds the EV curves");
    const double y_max = g.y_max;
    u->A->command("graph.seat:0");
    bool none = !u->views().graph().series.empty();
    for (const auto& x : u->views().graph().series) none = none && x.seat != 0;
    u->need(none, "the seat box removes its curves");
    u->A->command("graph.seat:0");
    u->A->command("graph.ev");
    u->need(u->views().graph().series.size() == eq, "both boxes back");
    u->h.record("u7-graph-boxes", u->ok,
                u->verdict("EV -> " + std::to_string(2 * eq) + " curves (y to " + std::to_string(int(y_max)) +
                           "), seat 0 off -> its curves gone"));
    return true;
  });
  // The explorer's header boxes: c / % and Full bars.
  add("u7-explorer-boxes", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    u->A->command("explorer.percent");
    bool pct = false;
    for (const auto& g : u->views().explorer().groups)
      for (const auto& r : g.rows)
        for (const auto& c : r.seats) pct = pct || (!c.text.empty() && c.text.back() == '%');
    u->need(pct && u->vb().get_explorer_percent(), "c / % shows shares");
    u->A->command("explorer.percent");
    u->A->command("explorer.full_bars");
    bool full = true;
    int bars = 0;
    for (const auto& g : u->views().explorer().groups)
      for (const auto& r : g.rows)
        for (const auto& c : r.seats)
          if (!c.blank && c.combos > 0) full = full && c.bar > 0.999f, ++bars;
    u->need(full && bars > 0 && u->vb().get_explorer_full_bars(), "Full bars fills every non-empty bar");
    u->A->command("explorer.full_bars");
    u->h.record("u7-explorer-boxes", u->ok, u->verdict("c / % and Full bars (" + std::to_string(bars) + " bars)"));
    return true;
  });
  // Another seat count draws the list form (one line per seat): the bridge gets three-seat rows for a frame.
  add("u7-three-seats", [u] {
    if (u->h.waited() < 1) return false;
    const auto& v = u->vb();
    u->rows_before = v.get_explorer_rows();
    u->seats_before = v.get_explorer_seats();
    std::vector<ExplorerRowData> rows;
    for (size_t i = 0; u->rows_before && i < u->rows_before->row_count() && rows.size() < 6; ++i) {
      ExplorerRowData d = *u->rows_before->row_data(i);
      std::vector<ExplorerCellData> cells;
      for (size_t k = 0; d.cells && k < d.cells->row_count(); ++k) cells.push_back(*d.cells->row_data(k));
      if (!cells.empty()) cells.push_back(cells.front());
      d.cells = std::make_shared<slint::VectorModel<ExplorerCellData>>(cells);
      rows.push_back(d);
    }
    v.set_explorer_rows(std::make_shared<slint::VectorModel<ExplorerRowData>>(rows));
    v.set_explorer_seats(std::make_shared<slint::VectorModel<slint::SharedString>>(
        std::vector<slint::SharedString>{"S1", "S2", "S3"}));
    return true;
  });
  add("u7-three-seats-check", [u] {
    if (u->h.waited() < 2) return false;
    u->start();
    const auto r = u->probe(views_slot::kExplorerRow0);
    u->need(r.valid() && u->row_h > 0 && r.h > 2 * u->row_h, "a row is a name line plus a line per seat");
    u->h.shot(u->win(), "u7_three_seats.png");
    u->vb().set_explorer_rows(u->rows_before);
    u->vb().set_explorer_seats(u->seats_before);
    u->h.record("u7-three-seats", u->ok,
                u->verdict("list form: row " + std::to_string(int(r.h)) + " px tall (two-sided " +
                           std::to_string(int(u->row_h)) + " px)"));
    return true;
  });
  // An action box: the explorer weights the acting seat's rows and blanks the other side; the graph sizes
  // the actor's markers.
  add("u7-action-select", [u] {
    if (u->h.waited() < 1) return false;
    u->A->command("filter.clear");
    const auto b = u->probe(views_slot::kBox0);
    if (b.valid()) press(u->win(), b.cx(), b.cy(), slint::PointerEventButton::Left);
    return true;
  });
  add("u7-action-select-check", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    const auto& x = u->views().explorer();
    bool blank = x.weighted && x.actor >= 0 && !x.groups.empty();
    for (const auto& g : x.groups)
      for (const auto& r : g.rows)
        for (size_t s = 0; s < r.seats.size(); ++s) blank = blank && (r.seats[s].blank == (int(s) != x.actor));
    u->need(blank, "the actor's rows weighted, the other side blank");
    int other = 0, actor = 0;
    for (const auto& s : u->views().graph().series) (s.seat == x.actor ? actor : other) += s.mark_count;
    u->need(actor > 0 && other == 0, "markers on the actor's curve only");
    u->h.record("u7-action-select", u->ok,
                u->verdict("box 0 -> weighted rows (actor " + std::to_string(x.actor) + "), " +
                           std::to_string(actor) + " markers on its curve"));
    u->h.shot(u->win(), "u7_action_select.png");
    u->A->command("browser.escape");  // the action filter
    return true;
  });
  // Suit rows: a click keeps one suit, again any; ⌘-click adds one.
  add("u7-suits", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    const auto c = u->probe(views_slot::kSuit0);  // row 0, ♠
    press(u->win(), c.cx(), c.cy(), slint::PointerEventButton::Left);
    return true;
  });
  add("u7-suits-check", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    const auto& f = u->filter();
    u->need(f.suits.size() >= 1 && f.suits[0] == 8, "row 0 = spades only");
    u->need(gs::app::filter_expression(f).empty(), "suits stay out of the expression");
    const auto on = u->vb().get_suit_on();
    bool chips = on && on->row_count() >= 4;
    for (int suit = 0; chips && suit < 4; ++suit) chips = on->row_data(size_t(suit)).value_or(-1) == (suit == 3 ? 1 : 0);
    u->need(chips, "the chips show it");
    int filtered = 0;
    for (const auto& c : u->A->browser().snapshot()->grid.cells) filtered += c.filtered;
    u->need(filtered > 0, "hands without a spade drop out of the grid");
    u->h.record("u7-suits", u->ok, u->verdict("1st card ♠ -> " + std::to_string(filtered) + " classes filtered"));
    const auto c = u->probe(views_slot::kSuit0);
    press(u->win(), c.cx(), c.cy(), slint::PointerEventButton::Left);  // again: any
    return true;
  });
  // A typed expression applies while it parses; an error keeps the last good filter.
  add("u7-expression", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    u->need(u->filter().empty(), "the suit row back to any");
    u->views().filter_edited("eq > 75");
    return true;
  });
  add("u7-expression-check", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    const gs::app::FilterSet good = u->filter();
    u->need(good.typed == "eq > 75" && good.picks.empty(), "typed 'eq > 75' applied");
    u->views().filter_edited("top_pair &&");
    const std::string err(u->vb().get_filter_error());
    u->need(!err.empty() && u->filter() == good, "an error keeps the last good filter");
    bool outlines = false;
    for (const auto& g : u->views().explorer().groups)
      for (const auto& r : g.rows) outlines = outlines || r.pick != 0;
    u->need(!outlines, "typed expressions outline no row");
    u->h.record("u7-expression", u->ok, u->verdict("'eq > 75' applied; 'top_pair &&' -> '" + err + "'"));
    u->views().filter_edited("top_pair || overpair");
    return true;
  });
  // The filter stays across navigation; Esc clears it after the pin / selection / action filter.
  add("u7-navigate", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->A->command("nav.action");  // the first action
    return true;
  });
  add("u7-navigate-check", [u] {
    if (u->loading() || u->h.waited() < 2) return false;
    u->start();
    const auto* s = u->A->browser().snapshot();
    u->need(s->node().header.path != "-" && s->node().header.path != "", "moved to a child");
    u->need(u->filter().typed == "top_pair || overpair", "the filter stayed");
    u->need(!u->views().explorer().groups.empty(), "explorer rows at the child");
    const std::string path = s->node().header.path;
    u->A->command("browser.escape");
    u->need(u->filter().empty(), "Esc cleared it (nothing pinned or selected)");
    u->h.record("u7-navigate", u->ok, u->verdict("filter kept at " + path + ", then Esc cleared it"));
    return true;
  });
  // ⇧⌘X switches to the explorer tab; the cell menu's Show in Range Explorer filters to the hand.
  add("u7-menu", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->start();
    const auto co = u->probe(views_slot::kTab0 + gs::app::kDockCombosTab);
    press(u->win(), co.cx(), co.cy(), slint::PointerEventButton::Left);
    u->need(u->vb().get_dock_tab() == gs::app::kDockCombosTab, "Combos tab first");
    u->A->command("analysis.range_explorer");
    u->need(u->vb().get_dock_tab() == gs::app::kDockRangeExplorerTab, "⇧⌘X back on the explorer");
    u->h.record("u7-menu-explorer", u->ok, u->verdict("Analysis ▸ Range Explorer -> the explorer tab"));
    // The cell menu is for the cell under the pointer: the grid's first cell.
    const auto g = u->vb().get_geometry().grid;
    const float cell = g.width / float(u->A->browser().snapshot()->grid.columns);
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{g.x + cell / 2, g.y + cell / 2}));
    return true;
  });
  add("u7-cell-menu", [u] {
    if (u->h.waited() < 2) return false;
    u->start();
    const auto* s = u->A->browser().snapshot();
    const auto co = u->probe(views_slot::kTab0 + gs::app::kDockCombosTab);
    press(u->win(), co.cx(), co.cy(), slint::PointerEventButton::Left);  // from another tab
    u->vb().invoke_cell_menu("cell.range_explorer");
    const int c = u->views().context_cell();
    const std::string name = c >= 0 && c < gs::app::kNumClasses && s ? gs::app::class_table()[size_t(c)].name : "";
    u->need(!name.empty() && u->filter().typed == name, "the filter is the hand ('" + u->filter().typed + "')");
    u->need(u->vb().get_dock_tab() == gs::app::kDockRangeExplorerTab, "the explorer tab shows");
    u->h.record("u7-cell-menu", u->ok, u->verdict("Show " + name + " in Range Explorer"));
    u->A->command("filter.clear");
    return true;
  });
  // Customize…: the sheet, errors block OK, a group becomes a row.
  add("u7-customize", [u] {
    if (u->h.waited() < 1) return false;
    u->settings_before = u->h.app->settings();
    u->A->command("explorer.customize");
    return true;
  });
  add("u7-customize-check", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    const auto& v = u->vb();
    u->need(v.get_customize_open(), "the sheet is open");
    u->h.shot(u->win(), "u7_customize.png");
    v.invoke_customize_edited("broken; top_pair &&");
    u->need(!std::string(v.get_customize_errors()).empty(), "an error shows");
    v.invoke_customize_accepted("broken; top_pair &&");
    u->need(v.get_customize_open(), "errors block OK");
    v.invoke_customize_edited("TRASH; (nothing) && (no_draw)");
    v.invoke_customize_accepted("TRASH; (nothing) && (no_draw)");
    u->need(!v.get_customize_open(), "OK closes it");
    const auto& c = u->h.app->settings().data.explorer.custom;
    u->need(c.size() == 1 && c[0].name == "TRASH", "the group saved in Settings");
    bool row = false;
    for (const auto& g : u->views().explorer().groups) row = row || (g.id == "custom" && !g.rows.empty());
    u->need(row, "a Custom group row");
    u->h.record("u7-customize", u->ok, u->verdict("Customize… -> 'TRASH' saved and listed; an error blocked OK"));
    return true;
  });
  // File ▸ Export ▸ Node as CSV… (scripted dialog) and the explorer's Copy.
  add("u7-exports", [u] {
    if (u->loading() || u->h.waited() < 1) return false;
    u->csv = u->h.docs / "u7_node.csv";
    std::error_code ec;
    fs::remove(u->csv, ec);
    // A scripted save dialog (the platform panels are checked by hand); the check restores the previous ones.
    auto sd = std::make_unique<ScriptedDialogs>();
    sd->answers.push_back(u->csv);
    u->dialogs_before = u->h.app->set_dialogs(std::move(sd));
    u->h.clear_events();
    u->A->command("browser.copy_box_range:0");  // the action box's menu: Copy Range Taking <action>
    u->A->command("explorer.row:custom:TRASH");
    u->A->command("file.export.csv");
    u->A->command("explorer.copy");
    return true;
  });
  add("u7-exports-check", [u] {
    std::error_code ec;
    if (!fs::exists(u->csv, ec) && u->h.waited() < 30) return false;
    u->start();
    std::ifstream in(u->csv);
    std::string line, header;
    int rows = 0, comments = 0;
    while (std::getline(in, line)) {
      if (line.starts_with("#")) ++comments;
      else if (header.empty()) header = line;
      else ++rows;
    }
    u->need(fs::exists(u->csv, ec) && rows > 0 && header.starts_with("seat,combo,class"), "the CSV file");
    u->need(comments == 4, "its header names the filter");
    u->need(u->h.saw_prefix("copied:"), "Copy put the filtered range on the clipboard");
    u->need(u->h.saw_prefix("status:Copied the range taking "), "Copy Range Taking the box's action");
    if (u->dialogs_before) u->h.app->set_dialogs(std::move(u->dialogs_before));
    u->h.record("u7-exports", u->ok,
                u->verdict("Node as CSV -> " + std::to_string(rows) + " rows, filter in the header; Copy -> range text"));
    return true;
  }, 60);
  // Screens: the explorer with a filter and a hover, light and dark.
  add("u7-screens", [u] {
    // The syntax help open under the field ("?"), then the pointer over the grid's corner: no tooltip in the shots.
    u->field_y = u->probe(views_slot::kFilterField).y;
    if (const auto q = u->probe(views_slot::kFilterHelp); q.valid())
      press(u->win(), q.cx(), q.cy(), slint::PointerEventButton::Left);
    const auto g = u->vb().get_geometry().grid;
    u->win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{g.x + 2, g.y + 2}));
    auto s = u->h.app->settings();
    s.appearance.theme = gs::app::UiTheme::kLight;
    u->h.app->set_settings(s);
    return true;
  });
  add("u7-screens-light", [u] {
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win(), "u7_browser_light.png");
    auto s = u->h.app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    u->h.app->set_settings(s);
    return true;
  });
  add("u7-screens-dark", [u] {
    if (u->h.waited() < 2) return false;
    const bool ok = u->h.shot(u->win(), "u7_browser_dark.png");
    // The help pushes the field up (it opens under it); "?" again closes it.
    const float y = u->probe(views_slot::kFilterField).y;
    const bool help = y < u->field_y - 1;
    u->h.record("u7-screens", ok && help,
                std::string(help ? "" : "wrong: the syntax help did not open (") +
                    "the Browser with the TRASH filter and the syntax help in light and dark (u7_browser_*.png)" +
                    (help ? "" : ")"));
    if (const auto q = u->probe(views_slot::kFilterHelp); q.valid())
      press(u->win(), q.cx(), q.cy(), slint::PointerEventButton::Left);
    // Restore the theme and drop the custom groups while TRASH is still picked: the field says the filter is off.
    u->h.app->set_settings(u->settings_before);
    return true;
  });
  add("u7-stale-group", [u] {
    if (u->h.waited() < 1) return false;
    u->start();
    const std::string err(u->vb().get_filter_error());
    u->need(err.find("TRASH") != std::string::npos, "the field names the missing group");
    u->A->command("filter.clear");
    u->need(std::string(u->vb().get_filter_error()).empty(), "Clear ends it");
    u->h.record("u7-stale-group", u->ok, u->verdict("TRASH removed while picked -> '" + err + "'"));
    u->A->command("nav.root");
    return true;
  });
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(700, "u7", add_u7_steps);

}  // namespace isolver
