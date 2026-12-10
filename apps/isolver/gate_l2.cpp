// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// L2: the Browser layout (gate_l2.cpp).
void Gate::steps_l2() {
  // ---- L2: the Browser layout (ui_layout_plan.md §3.2) ---------------------------------------------------
  // The three columns and the top row where Pio puts them, the node info box (heading, node id, Board, pot,
  // stacks, Refresh), the data buttons and options, the combo tiles (every combo at once), the board's card
  // chips, the node id's copies; then screenshots of each data view, the turn and the picker in both themes.
  // The proportions are checked at the gate's usual 1280 x 840 whatever size the window manager gave the
  // window (a tiling manager such as AeroSpace tiles it to half a screen); the size is restored after L2.
  add("l2-size", [this] {
    l2_size0 = win(A).size();
    l2_want_w = 1280;
    l2_want_h = 840;
    win(A).set_size(slint::LogicalSize({l2_want_w, l2_want_h}));
    return true;
  });
  add("l2-layout", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != "-" || waited < 2) return false;
    const auto& v = vb();
    const auto g = v.get_geometry();
    const float W = float(win(A).size().width) / win(A).scale_factor();
    float cw = 0, ch = 0, row = 0;
    const std::string proportions = l2_proportions(&cw, &ch, &row);
    const auto info_box = probe(views_slot::kNodeInfo), line = probe(views_slot::kLine),
               f1 = probe(views_slot::kFrameCombo), f2 = probe(views_slot::kFrameRunouts),
               graph = probe(views_slot::kGraph), strat = probe(views_slot::kStrategy0),
               board = probe(views_slot::kBoardButton), id = probe(views_slot::kNodeId),
               refresh = probe(views_slot::kRefresh);
    std::string bad;
    const auto need = [&bad](bool ok, const char* what) {
      if (!ok) bad += std::string(bad.empty() ? "" : ", ") + what;
    };
    need(g.grid.x < 0.03f * W && g.grid.x + g.grid.width > 0.40f * W && g.grid.x + g.grid.width < 0.50f * W, "grid x 0-47%");
    need(proportions.empty(), proportions.c_str());
    need(info_box.valid() && info_box.x < 0.05f * W && info_box.y + info_box.h <= g.grid.y, "node info top left");
    need(line.valid() && line.x > info_box.x + info_box.w - 1 && line.y < g.grid.y, "line right of the node info");
    if (gs::app::feature_available(gs::app::Feature::kRunouts))
      need(f1.valid() && f2.valid() && f1.x > line.x + line.w - 1 && f2.x > f1.x, "two frames right of the line");
    else
      need(!f1.valid() && !f2.valid(), "unbuilt U10 runout frames hidden");
    need(board.valid() && id.valid() && refresh.valid(), "Board, node id, Refresh");
    need(strat.valid() && strat.x > g.grid.x + g.grid.width && strat.x < 0.75f * W, "data buttons in the middle column");
    need(graph.valid() && graph.x > g.grid.x + g.grid.width && graph.x < 0.75f * W, "graph slot in the middle column");
    need(g.summary.x > 0.72f * W && g.combo.x > 0.72f * W, "action boxes and Combos in the right column");
    need(g.tiles.x > g.grid.x + g.grid.width && g.tiles.x < 0.75f * W && g.tiles.height > 100, "combo tiles in the middle");
    // Data buttons: Strategy, Strategy+EV, S+R, Compare (U15), then Range / Eq / EV per seat (Blockers hidden).
    const auto ds = v.get_data_strategy();
    need(ds->row_count() == 4 && ds->row_data(0)->enabled && ds->row_data(1)->enabled &&
             ds->row_data(2)->enabled && ds->row_data(3)->enabled &&
             std::string(ds->row_data(0)->title) == "Strategy" &&
             std::string(ds->row_data(1)->title) == "Strategy+EV" &&
             std::string(ds->row_data(2)->title) == "S+R" &&
             std::string(ds->row_data(3)->title) == "Compare",
         "Strategy, Strategy+EV, S+R, Compare on");
    bool rows = v.get_data_seats()->row_count() == s->node().seats.size();
    for (size_t r = 0; rows && r < v.get_data_seats()->row_count(); ++r) {
      const auto b = v.get_data_seats()->row_data(r)->buttons;
      rows = b->row_count() == 3 && std::string(b->row_data(0)->title) == "Range" &&
             std::string(b->row_data(1)->title) == "Eq" && std::string(b->row_data(2)->title) == "EV" &&
             !probe(views_slot::kSeat0 + views_slot::kSeatButtons * int(r) + 3).valid();
      for (int k = 0; rows && k < 3; ++k)
        rows = probe(views_slot::kSeat0 + views_slot::kSeatButtons * int(r) + k).valid();
    }
    need(rows, "a Range / Eq / EV row per seat (Blockers hidden)");
    const auto op = v.get_options();
    need(op->row_count() == 4 && op->row_data(0)->enabled && op->row_data(1)->enabled &&
             op->row_data(2)->enabled && op->row_data(3)->enabled,
         "refresh on click + U15 weight options shown");
    need(v.get_suit_rows()->row_count() == 2 && probe(views_slot::kSuit0).valid(), "suit rows");
    // Node info texts.
    need(std::string(v.get_node_heading()).find("Decision") != std::string::npos, "heading '... Decision'");
    need(std::string(v.get_node_pot_line()).starts_with("Pot ") && std::string(v.get_node_stacks_line()).starts_with("Stacks "),
         "pot and stacks lines");
    need(v.get_node_board_cards()->row_count() == s->node().header.board.size() &&
             probe(views_slot::kBoardCard0).valid(), "board cards");
    need(v.get_dock_tabs()->row_count() == 2 && v.get_dock_tab() == gs::app::kDockCombosTab, "tabs Range Explorer | Combos");
    if (l2_wm_sized())
      info("l2-proportions", "the window manager kept the window at " + std::to_string(int(W)) + " x " +
                                 std::to_string(int(float(win(A).size().height) / win(A).scale_factor())) +
                                 " instead of 1280 x 840: cells " + std::to_string(int(cw)) + "x" +
                                 std::to_string(int(ch)) + " not checked for squareness (top row " +
                                 std::to_string(int(row)) + " px still checked)");
    record("l2-layout", bad.empty(),
           bad.empty()
               ? "grid " + std::to_string(int(g.grid.x)) + "-" +
                     std::to_string(int(g.grid.x + g.grid.width)) + " of " + std::to_string(int(W)) +
                     " px, cells " + std::to_string(int(cw)) + "x" + std::to_string(int(ch)) + ", top row " +
                     std::to_string(int(row)) + " px; " +
                     std::string(gs::app::feature_available(gs::app::Feature::kRunouts)
                                     ? "node info, line, two frames on top"
                                     : "node info, line on top") +
                     "; data buttons, options, "
                     "graph, tiles in the middle; action boxes, tabs on the right; heading '" +
                     std::string(v.get_node_heading()) + "', '" + std::string(v.get_node_pot_line()) + "'"
               : "wrong: " + bad + " (grid " + std::to_string(int(g.grid.width)) + "x" +
                     std::to_string(int(g.grid.height)) + " at y " + std::to_string(int(g.grid.y)) +
                     ", cells " + std::to_string(int(cw)) + "x" + std::to_string(int(ch)) + ", top row " +
                     std::to_string(int(row)) + " px, window " + std::to_string(int(W)) + " wide)");
    // The node id: a click turns the text into a field.
    events.clear();
    click(win(A), id.cx(), id.cy());
    return true;
  });
  add("l2-node-id", [this] {
    if (waited < 1) return false;
    l2_ok = A->window()->get_node_field_focused();
    A->window()->invoke_focus_browser();
    saved_clipboard = std::string(A->window()->invoke_paste_from_clipboard());
    A->window()->invoke_copy_to_clipboard(slint::SharedString(""));
    events.clear();
#ifndef __APPLE__
    // Right click on the node id ▸ its first item, Copy Node ID (r:0 form), through the real menu.
    const auto id = probe(views_slot::kNodeId);
    u4b_menu_x = id.x + 16.0f;
    u4b_menu_y = id.cy();
    click(win(A), u4b_menu_x, u4b_menu_y, slint::PointerEventButton::Right);
#else
    // macOS: the menu is a native NSMenu popup (modal tracking loop); its item runs as a command here.
    A->command("browser.copy_node_id:pio");
#endif
    return true;
  });
#ifndef __APPLE__
  add("l2-node-id-menu", [this] {
    if (waited < 1) return false;
    shot(win(A), "l2_node_id_menu.png");
    click(win(A), u4b_menu_x + 30, u4b_menu_y + 14);  // the first item
    return true;
  });
#endif
  add("l2-node-id-check", [this] {
    if (waited < 1) return false;
    const bool focused = l2_ok;
    const std::string pio(A->window()->invoke_paste_from_clipboard());
    const bool via_menu = saw("command:browser.copy_node_id:pio");
    A->command("browser.copy_node_id:canonical");
    const std::string canon(A->window()->invoke_paste_from_clipboard());
    A->command("browser.copy_node_link");
    const std::string link(A->window()->invoke_paste_from_clipboard());
    const bool linked = link.starts_with("isolver://open?sol=");
    record("l2-node-id",
           focused && via_menu && pio == A->browser().node_id(gs::app::NodeIdForm::kPio) &&
               canon == A->browser().node_id(gs::app::NodeIdForm::kCanonical),
           std::string("click on the node id -> the field ") + (focused ? "focused" : "NOT focused") +
#ifndef __APPLE__
               "; right click ▸ Copy Node ID (r:0 form) '" +
#else
               "; Copy Node ID (r:0 form; macOS: the native menu's item as a command) '" +
#endif
               pio + "', (canonical) '" + canon + "'");
    info("l2-node-link", linked ? "Copy Link to Node '" + link + "'"
                                : "Copy Link to Node: no saved solution in the gate's job (status message instead)");
    A->window()->invoke_copy_to_clipboard(slint::SharedString(saved_clipboard));
    return true;
  });
  // Combo tiles: every combo of the hovered class in one grid (user decision at the L2 + L4 integration), in
  // the app core's shape (gs::app::tile_grid: suited 2 x 2, pair 3 x 2, offsuit 3 x 4). Hover a class of each
  // kind in the acting range; each tile (ViewsProbe kTile0 + i, as laid out) must lie inside the tiles panel
  // and not overlap another. Then ⌥: the tiles stay on the class while the pointer moves to another one.
  for (const gs::app::ClassKind kind :
       {gs::app::ClassKind::kSuited, gs::app::ClassKind::kPair, gs::app::ClassKind::kOffsuit}) {
    const std::string kn = kind == gs::app::ClassKind::kSuited ? "suited"
                           : kind == gs::app::ClassKind::kPair ? "pair"
                                                               : "offsuit";
    add("l2-tiles-hover-" + kn, [this, kind] {
      l2_cell = cell_of_kind(kind);
      hover_cell(l2_cell);
      return true;
    });
    add("l2-tiles-" + kn, [this, kn] {
      if (waited < 2) return false;
      const auto& v = vb();
      const std::string name = l2_cell >= 0 ? gs::app::class_table()[size_t(l2_cell)].name : "-";
      const int n = int(v.get_tiles()->row_count());
      const int want = l2_cell >= 0 ? gs::app::class_table()[size_t(l2_cell)].count : -1;
      const gs::app::TileGrid g = gs::app::tile_grid(want);
      const auto panel = v.get_geometry().tiles;
      int inside = 0, overlaps = 0;
      float tw = 0, th = 0;
      std::vector<ViewsProbeRect> rects;
      for (int i = 0; i < n && i < views_slot::kTileProbes; ++i) {
        const ViewsProbeRect r = probe(views_slot::kTile0 + i);
        rects.push_back(r);
        tw = r.w, th = r.h;
        inside += r.valid() && r.x >= panel.x - 0.5f && r.y >= panel.y - 0.5f &&
                  r.x + r.w <= panel.x + panel.width + 0.5f && r.y + r.h <= panel.y + panel.height + 0.5f;
      }
      for (size_t a = 0; a < rects.size(); ++a)
        for (size_t b = a + 1; b < rects.size(); ++b)
          overlaps +=
              rects[a].x + rects[a].w > rects[b].x + 0.5f && rects[b].x + rects[b].w > rects[a].x + 0.5f &&
              rects[a].y + rects[a].h > rects[b].y + 0.5f && rects[b].y + rects[b].h > rects[a].y + 0.5f;
      // The reference product's order, read off the tiles' cards: offsuit one row per suit of the high card
      // (A♠K♥ A♠K♦ A♠K♣ / A♥K♠ …), pairs by the second suit (Q♠Q♥ Q♠Q♦ Q♥Q♦ / Q♠Q♣ …), suited ♠ ♥ / ♦ ♣.
      auto card = [&](int i, int k) {
        const auto t = v.get_tiles()->row_data(size_t(i));
        const auto c = t && size_t(k) < t->cards->row_count() ? t->cards->row_data(size_t(k)) : std::nullopt;
        return c ? std::string(c->text) : std::string("?");
      };
      std::string first_row;
      for (int i = 0; i < n && i < g.columns; ++i) first_row += (i ? " " : "") + card(i, 0) + card(i, 1);
      bool order = n == want && n >= 4;
      if (order && kn == "offsuit")
        for (int i = 0; i < n; ++i) order = order && card(i, 0) == card((i / g.columns) * g.columns, 0) &&
                                            (i % g.columns != 0 || i == 0 || card(i, 0) != card(i - 1, 0));
      if (order && kn == "pair")  // Q♠Q♥ Q♠Q♦ Q♥Q♦: the second card's suit rises along the first row
        order = card(0, 0) == card(1, 0) && card(2, 0) == card(0, 1) && card(1, 1) == card(2, 1);
      if (order && kn == "suited") order = card(0, 0) != card(1, 0) && card(1, 0) != card(2, 0);
      const bool ok = l2_cell >= 0 && std::string(v.get_tiles_title()) == name && n == want &&
                      v.get_tiles_columns() == g.columns && v.get_tiles_rows() == g.rows && inside == n &&
                      overlaps == 0 && order;
      record("l2-tiles-" + kn, ok,
             "hover " + name + " -> first row " + first_row + (order ? "" : " (WRONG order)") + ", " +
                 std::to_string(n) + " tiles of " + std::to_string(want) + " in " +
                 std::to_string(v.get_tiles_columns()) + " x " + std::to_string(v.get_tiles_rows()) +
                 " (core " + std::to_string(g.columns) + " x " + std::to_string(g.rows) + "), " +
                 std::to_string(inside) + " inside the panel " + std::to_string(int(panel.width)) + " x " +
                 std::to_string(int(panel.height)) + ", " + std::to_string(overlaps) + " overlapping; tile " +
                 std::to_string(int(tw)) + " x " + std::to_string(int(th)));
      shot(win(A), "l2_tiles_" + kn + ".png");
      if (kn == "offsuit") l2_ok = true;
      return true;
    });
  }
  // ⌥ freeze: with Alt held the pointer moves to another class and the tiles stay; let go, they follow.
  add("l2-tiles-freeze", [this] {
    l2_detail = gs::app::class_table()[size_t(std::max(l2_cell, 0))].name;
    events.clear();
    win(A).dispatch_key_press_event(u8(kc::Alt));
    hover_cell(l2_cell == 0 ? 1 : 0);  // AA (or AKs)
    return true;
  });
  add("l2-tiles-frozen", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const std::string held(v.get_tiles_title());
    const bool marked = v.get_combo_frozen();  // the tiles' "frozen (⌥)" note
    const bool frozen = marked && held == l2_detail && v.get_tiles()->row_count() > 0;
    win(A).dispatch_key_release_event(u8(kc::Alt));
    hover_cell(l2_cell == 0 ? 1 : 0);
    l2_ok = frozen;
    l2_detail = "⌥ held, pointer on " + gs::app::class_table()[size_t(l2_cell == 0 ? 1 : 0)].name +
                " -> tiles '" + held + "' (" + (marked ? "frozen" : "NOT frozen") + ")";
    return true;
  });
  add("l2-tiles-unfrozen", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const std::string want = gs::app::class_table()[size_t(l2_cell == 0 ? 1 : 0)].name;
    const bool follows = !v.get_combo_frozen() && std::string(v.get_tiles_title()) == want;
    record("l2-tiles-freeze", l2_ok && follows,
           l2_detail + "; ⌥ let go -> tiles '" + std::string(v.get_tiles_title()) + "' (" +
               std::to_string(v.get_tiles()->row_count()) + " tiles, " +
               std::to_string(v.get_tiles_columns()) + " x " + std::to_string(v.get_tiles_rows()) + ")");
    // Options: "Update the tiles on click only" is the refresh-on-hover setting, inverted.
    l2_hover_before = app.settings().data.refresh_on_hover;
    events.clear();
    const auto o = probe(views_slot::kOption0);
    click(win(A), o.cx(), o.cy());
    return true;
  });
  add("l2-option", [this] {
    if (waited < 1) return false;
    const auto o = vb().get_options()->row_data(0);
    const bool on = saw("command:browser.option:refresh_on_click") &&
                    app.settings().data.refresh_on_hover == !l2_hover_before && o && o->checked == l2_hover_before;
    record("l2-option", on, std::string("click on 'Update the tiles on click only' -> refresh on hover ") +
                                (app.settings().data.refresh_on_hover ? "on" : "off") + ", the box " +
                                (o && o->checked ? "checked" : "clear"));
    auto s = app.settings();
    s.data.refresh_on_hover = l2_hover_before;
    app.set_settings(s);
    A->browser().go_to(l2_turn_path);
    return true;
  });
  // The turn: the board's fourth card was dealt on this line; its chip opens the picker at that chance node.
  add("l2-turn", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != l2_turn_path || waited < 2) return false;
    const auto& v = vb();
    const auto cards = v.get_node_board_cards();
    l2_ok = cards->row_count() == 4 && cards->row_data(3)->box >= 0 && cards->row_data(0)->box < 0;
    l2_detail = std::to_string(cards->row_count()) + " board cards, the turn's chip -> line box " +
                std::to_string(cards->row_count() == 4 ? cards->row_data(3)->box : -1);
    shot(win(A), "l2_turn.png");
    const auto c = probe(views_slot::kBoardCard0 + 3);
    events.clear();
    click(win(A), c.cx(), c.cy());
    return true;
  });
  add("l2-turn-picker", [this] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || waited < 2) return false;
    l2_ok = l2_ok && A->window()->global<BrowserNav>().get_pick_open();
    shot(win(A), "l2_picker.png");
    A->window()->global<BrowserNav>().invoke_close_pick();
    events.clear();
    const auto b = probe(views_slot::kBoardButton);
    click(win(A), b.cx(), b.cy());
    return true;
  });
  add("l2-board-button", [this] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || waited < 1) return false;
    l2_ok = l2_ok && saw("command:nav.choose_card") && A->window()->global<BrowserNav>().get_pick_open();
    A->window()->global<BrowserNav>().invoke_close_pick();
    events.clear();
    const auto c = probe(views_slot::kBoardCard0);  // a card of the spot's own board
    click(win(A), c.cx(), c.cy());
    return true;
  });
  add("l2-board", [this] {
    if (waited < 1) return false;
    record("l2-board", l2_ok && saw("board-card:0") && !A->browser().chance_pick(),
           l2_detail + " (picker open); Board button -> nav.choose_card -> picker; a flop card -> a status note");
    l2_theme_before = app.settings().appearance.theme;
    return true;
  });
  // Screens in both themes: each data view at the root (with the tiles of a hovered class), the turn, the
  // tiles of a suited class, a pair and an offsuit class (Strategy at the root), and the picker.
  {
    struct Scene {
      const char* name;
      const char* command;  // "" = none; "@ev" = the actor's EV, "@range" = the other seat's Range
      const char* path;
      int hover = -1;  // -1: the class of the tiles steps (l2_cell); else a gs::app::ClassKind
    };
    static const Scene kScenes[] = {
        {"root", "view.data:strategy", "-"},
        {"strategy_ev", "view.data:strategy_ev", "-"},
        {"ev", "@ev", "-"},
        {"equity", "@equity", "-"},
        {"range", "@range", "-"},
        {"tiles_suited", "view.data:strategy", "-", int(gs::app::ClassKind::kSuited)},
        {"tiles_pair", "view.data:strategy", "-", int(gs::app::ClassKind::kPair)},
        {"tiles_offsuit", "view.data:strategy", "-", int(gs::app::ClassKind::kOffsuit)},
        // The smallest tiles (offsuit, 3 x 4) with the longest lines: each action's frequency and EV, and a
        // node facing a bet (Fold, Call), where the EV line goes to "+N".
        {"tiles_strategy_ev", "view.data:strategy_ev", "-", int(gs::app::ClassKind::kOffsuit)},
        {"tiles_facing", "view.data:strategy_ev", "X/B18", int(gs::app::ClassKind::kOffsuit)},
        {"tiles_ev", "@ev", "-", int(gs::app::ClassKind::kOffsuit)},
        {"turn", "view.data:strategy", "X/X/D8d"},  // last: the picker below opens at the turn
    };
    for (const gs::app::UiTheme theme : {gs::app::UiTheme::kLight, gs::app::UiTheme::kDark}) {
      const std::string tn = theme == gs::app::UiTheme::kDark ? "dark" : "light";
      add("l2-theme-" + tn, [this, theme] {
        auto s = app.settings();
        s.appearance.theme = theme;
        app.set_settings(s);
        return true;
      });
      for (const Scene& sc : kScenes) {
        add("l2-scene-" + tn + "-" + sc.name, [this, sc] {
          if (A->browser().loading() || waited < 1) return false;
          if (A->browser().path() != sc.path) {
            A->browser().go_to(sc.path);
            return false;
          }
          const auto* s = A->browser().snapshot();
          if (!s) return false;
          std::string cmd = sc.command;
          int actor = std::max(0, s->node().header.actor), other = actor;
          for (const auto& seat : s->node().seats)
            if (seat.index != actor) other = seat.index;
          if (cmd == "@ev") cmd = "view.data:ev:" + std::to_string(actor);
          if (cmd == "@equity") cmd = "view.data:equity:" + std::to_string(actor);
          if (cmd == "@range") cmd = "view.data:range:" + std::to_string(other);
          A->command(cmd);
          hover_cell(sc.hover < 0 ? std::max(0, l2_cell) : cell_of_kind(gs::app::ClassKind(sc.hover)));
          return true;
        });
        add("l2-shot-" + tn + "-" + sc.name, [this, sc, tn] {
          if (A->browser().loading() || waited < 2) return false;
          shot(win(A), "l2_" + std::string(sc.name) + "_" + tn + ".png");
          // Every tile line shows its label, its short label or (an action's) the swatch alone; no value is
          // elided (no bare "…").
          const TileText t = tile_text();
          const std::string name = sc.name;
          if (t.tiles > 0) {
            l2_text[tn] += (l2_text[tn].empty() ? "" : "; ") + name + " " +
                           std::string(vb().get_tiles_title()) + " " + t.str();
            if (!l2_text_ok.contains(tn)) l2_text_ok[tn] = true;
            l2_text_ok[tn] = l2_text_ok[tn] && t.ok();
          }
          if (name == "tiles_strategy_ev")
            record("l2-tiles-strategy-ev-" + tn,
                   t.ok() && t.tiles == 12 && t.label + t.short_label + t.swatch > 0,
                   "Strategy+EV, hover " + std::string(vb().get_tiles_title()) + " (" +
                       std::to_string(t.tiles) + " tiles " + std::to_string(vb().get_tiles_columns()) +
                       " x " + std::to_string(vb().get_tiles_rows()) + "): " + t.str());
          if (name == "tiles_facing")
            info("l2-tiles-more-" + tn, "facing a bet (" + A->browser().path() + "), Strategy+EV, hover " +
                                            std::string(vb().get_tiles_title()) + ": " + t.str());
          return true;
        });
      }
      add("l2-picker-" + tn, [this, tn] {
        record("l2-tiles-text-" + tn, l2_text_ok.contains(tn) && l2_text_ok[tn], l2_text[tn]);
        A->command("nav.choose_card");
        return true;
      });
      add("l2-picker-shot-" + tn, [this, tn] {
        const auto* p = A->browser().chance_pick();
        if (!p || p->loading || waited < 2) return false;
        shot(win(A), "l2_picker_" + tn + ".png");
        A->window()->global<BrowserNav>().invoke_close_pick();
        return true;
      });
    }
    add("l2-themes-done", [this] {
      if (waited < 1) return false;
      record("l2-screens", A->window()->global<ThemeState>().get_id() == ThemeId::Dark,
             "l2_{root,strategy_ev,ev,equity,range,tiles_suited,tiles_pair,tiles_offsuit,tiles_strategy_ev,"
             "tiles_facing,tiles_ev,turn,picker}_{light,dark}.png");
      auto s = app.settings();
      s.appearance.theme = l2_theme_before;
      app.set_settings(s);
      A->command("view.data:strategy");
      A->browser().go_to("-");
      return true;
    });
    add("l2-back-to-root", [this] {
      return !A->browser().loading() && A->browser().path() == "-" && waited >= 1;
    });
    // A 1920 x 1080 window: the top row keeps its height, the grid takes the rest with square cells, and the
    // per-action numbers fit the cells (the grid measures their widest lines; Strategy at the root). Then the
    // same window in the dark theme.
    add("l2-big", [this] {
      l2_size = win(A).size();
      l2_want_w = 1920;
      l2_want_h = 1080;
      win(A).set_size(slint::LogicalSize({l2_want_w, l2_want_h}));
      return true;
    });
    add("l2-big-check", [this] {
      if (A->browser().loading() || waited < 2) return false;
      const auto& v = vb();
      const float sf = win(A).scale_factor(), W = float(win(A).size().width) / sf,
                  H = float(win(A).size().height) / sf;
      float cw = 0, ch = 0, row = 0;
      const std::string bad = l2_proportions(&cw, &ch, &row);
      const auto cells = v.get_grid_cells();
      int with_numbers = 0;
      for (size_t k = 0; k < cells->row_count(); ++k)
        with_numbers += !std::string(cells->row_data(k)->numbers).empty();
      const std::string detail =
          std::to_string(int(W)) + " x " + std::to_string(int(H)) + ": cells " + std::to_string(int(cw)) +
          "x" + std::to_string(int(ch)) + ", top row " + std::to_string(int(row)) + " px, grid from y " +
          std::to_string(int(v.get_geometry().grid.y)) + "; per-action numbers " +
          (v.get_geometry().numbers ? "fit, shown" : "do NOT fit") + " at " +
          std::to_string(int(v.get_geometry().numbers_font)) + " px (" + std::to_string(with_numbers) +
          " cells carry them); tiles " + tile_text().str();
      shot(win(A), "l2_big.png");
      if (W < 1900 || H < 1060)
        info("l2-big", "the window did not take 1920 x 1080 (" + detail +
                           "); proportions checked at the default size only");
      else
        record(
            "l2-big",
            bad.empty() && v.get_geometry().numbers && with_numbers > 0 && row <= 140.0f && tile_text().ok(),
            bad.empty() ? detail : "wrong: " + bad + "; " + detail);
      l2_theme_before = app.settings().appearance.theme;
      auto s = app.settings();
      s.appearance.theme = gs::app::UiTheme::kDark;
      app.set_settings(s);
      return true;
    });
    add("l2-big-dark", [this] {
      if (waited < 2) return false;
      shot(win(A), "l2_big_dark.png");
      auto s = app.settings();
      s.appearance.theme = l2_theme_before;
      app.set_settings(s);
      win(A).set_size(l2_size);
      return true;
    });
    add("l2-big-restored", [this] {
      if (waited < 2) return false;
      // The Board button on the flop's root: no deal above, so a note instead of the picker.
      events.clear();
      const auto b = probe(views_slot::kBoardButton);
      click(win(A), b.cx(), b.cy());
      return true;
    });
    add("l2-board-root", [this] {
      if (waited < 1) return false;
      record("l2-board-root",
             A->browser().path() == "-" && !vb().get_can_choose_card() && saw("board-card:-1") &&
                 !saw("command:nav.choose_card") && !A->browser().chance_pick(),
             "Board button at the root (no deal above) -> the note that the board is the spot's, no picker; "
             "tooltip '" +
                 std::string(vb().get_board_tip()).substr(0, 60) + "'");
      win(A).set_size(l2_size0);
      return true;
    });
  }
  // ---- end L2 ---------------------------------------------------------------------------------------------
}
const GateStepRegistration kGateSteps_l2(400, "l2", [](const GateHooks& h) { h.gate->steps_l2(); });

}  // namespace isolver::gate_core
