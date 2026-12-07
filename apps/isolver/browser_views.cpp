#include "browser_views.hpp"

#include <algorithm>

#include "app/cards.hpp"
#include "app/commands.hpp"
#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "app/pk_cards.hpp"

namespace isolver {

using gs::app::GridModel;
using pk::str;

namespace {

bool g_views_probes = false;  // set_views_probes_enabled

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

ViewOptionData option_data(const gs::app::ViewOption& o) {
  ViewOptionData d{};
  d.id = str(o.id);
  d.title = str(o.title);
  d.shortcut = str(o.shortcut);
  d.tip = str(o.tip);
  d.enabled = o.enabled;
  d.checked = o.checked;
  return d;
}

std::vector<ViewOptionData> options(const std::vector<gs::app::ViewOption>& v) {
  std::vector<ViewOptionData> out;
  out.reserve(v.size());
  for (const auto& o : v) out.push_back(option_data(o));
  return out;
}

std::string class_names(const std::vector<int>& classes) {
  if (classes.size() == 1) return gs::app::class_table()[size_t(classes[0])].name;
  return std::to_string(classes.size()) + " hands";
}

GridBandData band_data(const gs::app::GridBand& b) {
  GridBandData d{};
  d.cell = b.cell;
  d.x0 = b.x0;
  d.x1 = b.x1;
  d.color = pk::color(b.color);
  return d;
}

std::string with_shortcut(std::string_view id, const std::string& text) {
  if (const auto* c = gs::app::find_command(id); c && !c->shortcut.empty())
    return text + "  (" + gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) + ")";
  return text;
}

}  // namespace

void set_views_probes_enabled(bool on) { g_views_probes = on; }

ViewsProbeRect views_probe(const ViewsBridge& b, int slot) {
  const auto m = b.get_probes();
  if (!m || slot < 0 || size_t(slot) >= m->row_count()) return {};
  const auto r = m->row_data(size_t(slot));
  if (!r) return {};
  return {r->x, r->y, r->width, r->height};
}

BrowserViews::BrowserViews(slint::ComponentHandle<DocumentWindow>& window, Host host)
    : window_(window),
      host_(std::move(host)),
      menu_copy_(vec<MenuEntry>()),
      menu_select_(vec<MenuEntry>()),
      menu_later_(vec<MenuEntry>()),
      seats_(vec<NodeSeatData>()),
      data_strategy_(vec<ViewOptionData>()),
      options_(vec<ViewOptionData>()),
      data_seats_(vec<DataRowData>()),
      board_cards_(vec<BoardCardData>()),
      tiles_(vec<ComboTileData>()),
      dock_tabs_(vec<DockTabData>()),
      probes_(std::make_shared<slint::VectorModel<ViewsRect>>(std::vector<ViewsRect>(size_t(views_slot::kCount)))),
      outlined_(vec<int>()) {}

BrowserViews::~BrowserViews() {
  const ViewsBridge& b = bridge();
  b.on_command([](slint::SharedString) {});
  b.on_cell_hovered([](int) {});
  b.on_context_cell([](int) {});
  b.on_cell_clicked([](int) {});
  b.on_cell_toggled([](int) {});
  b.on_cell_activated([](int) {});
  b.on_focus_moved([](int) {});
  b.on_freeze_changed([](bool) {});
  b.on_cell_menu([](slint::SharedString) {});
  b.on_action_clicked([](int, bool) {});
  b.on_filter_cleared([] {});
  b.on_combo_sort_requested([](int) {});
  b.on_combo_copy_requested([] {});
  b.on_dock_tab_clicked([](int) {});
  b.on_tiles_page([](int) {});
  b.on_board_card_clicked([](int) {});
}

const ViewsBridge& BrowserViews::bridge() const { return window_->global<ViewsBridge>(); }

const gs::app::BrowserSnapshot* BrowserViews::snapshot() const {
  return ws_ ? ws_->browser().snapshot() : nullptr;
}

void BrowserViews::bind(gs::app::Workspace* ws) {
  ws_ = ws;
  const ViewsBridge& b = bridge();
  b.set_grid_cells(grid_.cells);
  b.set_grid_bands(grid_.bands);
  b.set_grid_descriptions(grid_.descriptions);
  b.set_grid_selected(grid_.selected);
  b.set_grid_outlined(outlined_);
  b.set_actions(summary_.actions);
  b.set_mix_bands(summary_.mix);
  b.set_chip_selected(summary_.selected);
  b.set_chip_states(summary_.chip_states);
  b.set_chip_descriptions(summary_.descriptions);
  b.set_heat_stops(heat_.stops);
  b.set_combo_rows(combo_.rows);
  b.set_combo_columns(combo_.columns);
  b.set_combo_statuses(combo_.statuses);
  b.set_combo_descriptions(combo_.descriptions);
  b.set_combo_matrix(combo_.matrix);
  b.set_combo_matrix_rows(combo_.matrix_rows);
  b.set_combo_matrix_columns(combo_.matrix_columns);
  b.set_menu_copy(menu_copy_);
  b.set_menu_select(menu_select_);
  b.set_menu_later(menu_later_);
  b.set_node_seats(seats_);
  b.set_node_board_cards(board_cards_);
  b.set_data_strategy(data_strategy_);
  b.set_data_seats(data_seats_);
  b.set_options(options_);
  b.set_tiles(tiles_);
  {
    std::vector<slint::SharedString> rows;
    for (const auto& r : gs::app::suit_filter_rows(gs::app::kHoldemHandCards)) rows.push_back(str(r));
    b.set_suit_rows(std::make_shared<slint::VectorModel<slint::SharedString>>(rows));
  }
  b.set_suit_tip(str("Showing only hands of chosen suits arrives in v0.2"));
  b.set_range_explorer_text(
      str("Hand categories (made hands, draws, blockers) with their frequencies and EV arrive in v0.2. The "
          "Combos tab lists every combo of the hovered hand."));
  b.set_node_id_tip(str(with_shortcut("nav.go_to_node", "Click to type a node id") +
                        "; right-click to copy it in either form or as a link"));
  {
    std::vector<DockTabData> tabs;
    for (const auto& t : gs::app::dock_tabs()) tabs.push_back(DockTabData{str(t.title), t.enabled});
    dock_tabs_->set_vector(tabs);
    b.set_dock_tabs(dock_tabs_);
    b.set_dock_tab(dock_tab_);
  }
  b.set_probes(probes_);
  b.set_probes_on(g_views_probes);
  b.set_probe_epoch(++probe_epoch_);

  b.on_command([this](slint::SharedString id) {
    if (host_.command) host_.command(std::string_view(id));
  });
  // Grid interaction (gui_s1_components.md §4.2 item 1): GridInteraction is the state; the grid reports.
  b.on_cell_hovered([this](int c) {
    if (!ws_ || !host_.settings().data.refresh_on_hover) return;
    if (interaction_.hover(c)) apply_combo();
  });
  b.on_context_cell([this](int c) {
    if (c == context_cell_) return;
    context_cell_ = c;
    apply_menus();
  });
  b.on_cell_clicked([this](int c) {
    host_.emit("cell-clicked:" + std::to_string(c));
    interaction_.click(c, false);
    apply_grid();
    apply_combo();
  });
  b.on_cell_toggled([this](int c) {
    host_.emit("cell-toggled:" + std::to_string(c));
    interaction_.click(c, true);
    apply_grid();
    apply_combo();
  });
  b.on_cell_activated([this](int c) {
    host_.emit("cell-activated:" + std::to_string(c));
    interaction_.activate(c);
    apply_grid();
    apply_combo();
  });
  b.on_focus_moved([this](int c) {
    interaction_.focused = c;
    apply_combo();
  });
  b.on_freeze_changed([this](bool f) {
    host_.emit(std::string("freeze:") + (f ? "on" : "off"));
    interaction_.frozen = f;
    bridge().set_combo_frozen(f);
  });
  b.on_cell_menu([this](slint::SharedString id) { cell_menu(std::string_view(id)); });
  // Action filter (cut-list item 1).
  b.on_action_clicked([this](int a, bool add) {
    host_.emit("action-clicked:" + std::to_string(a) + (add ? "+" : ""));
    filter_ = gs::app::toggled(filter_, a, add);
    apply_grid();
  });
  b.on_filter_cleared([this] {
    host_.emit("filter-cleared");
    filter_.clear();
    apply_grid();
  });
  // Combos tab.
  b.on_combo_sort_requested([this](int col) {
    host_.emit("combo-sort:" + std::to_string(col));
    if (const auto c = gs::app::sort_on_click(combo_table_, col, combo_.sort_column, combo_.descending)) {
      combo_sort_ = c->sort;
      combo_descending_ = c->descending;
      apply_combo();
    }
  });
  b.on_combo_copy_requested([this] {
    if (!combo_table_.rows.empty()) host_.copy(gs::app::combo_table_tsv(combo_table_), "combo table");
  });
  // Right column tabs.
  b.on_dock_tab_clicked([this](int i) {
    host_.emit("dock-tab:" + std::to_string(i));
    const auto tabs = gs::app::dock_tabs();
    if (i < 0 || size_t(i) >= tabs.size() || !tabs[size_t(i)].enabled) return;
    dock_tab_ = i;
    bridge().set_dock_tab(i);
  });
  // Combo tiles: the pager.
  b.on_tiles_page([this](int d) {
    host_.emit("tiles-page:" + std::to_string(d));
    tiles_page_ = std::max(0, tiles_page_ + d);
    apply_combo();
  });
  // A card of the spot's own board (no chance node on this line): it is changed on the tree tab.
  b.on_board_card_clicked([this](int i) {
    host_.emit("board-card:" + std::to_string(i));
    host_.status(i < 0 ? "No card is dealt above this node: the board is the spot's, change it on the tree-building tab"
                       : "That card is part of the spot's board: change the board on the tree-building tab");
  });
}

// ---- State -------------------------------------------------------------------------------------------------

void BrowserViews::apply_state() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto& p = ws_->panels();
  b.set_has_source(bm.source() != nullptr);
  b.set_show_node(p.node);
  b.set_show_combo(p.combo);
  b.set_show_dock(p.dock);
  b.set_show_heat(gs::app::shows_heat_map(bm.view().mode));
  b.set_grid_numbers(host_.settings().appearance.action_numbers);
  b.set_can_copy_link(!ws_->solution_id().empty());
  // The Board button: the picker of the nearest deal above, or (none, e.g. on the flop) a note.
  const bool can_choose = ws_->can("nav.choose_card");
  b.set_can_choose_card(can_choose);
  b.set_board_tip(str(can_choose ? with_shortcut("nav.choose_card", "Choose the card of the nearest deal above this node")
                                 : std::string("No card is dealt above this node: the board is the spot's (change it on "
                                               "the tree-building tab)")));
  apply_data();
  apply_node();
}

void BrowserViews::apply_data() {
  if (!ws_) return;
  const auto* s = snapshot();
  const auto platform = gs::app::current_platform();
  const gs::app::DataButtons d = gs::app::data_buttons(ws_->browser().view(), s ? s->node().seats : gs::api::SeatVec{},
                                                       s ? s->node().header.actor : -1, platform);
  pk::sync(*data_strategy_, options(d.strategy));
  std::vector<DataRowData> rows;
  for (const auto& r : d.seats) {
    DataRowData row{};
    row.label = str(r.label);
    row.buttons = std::make_shared<slint::VectorModel<ViewOptionData>>(options(r.buttons));
    rows.push_back(row);
  }
  // Rows carry their own models: replace them only when a title or state moved.
  bool same = data_seats_->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) {
    const auto old = data_seats_->row_data(i);
    same = old && old->label == rows[i].label && old->buttons->row_count() == d.seats[i].buttons.size();
    for (size_t k = 0; same && k < d.seats[i].buttons.size(); ++k)
      same = old->buttons->row_data(k) == options(d.seats[i].buttons)[k];
  }
  if (!same) data_seats_->set_vector(rows);

  // Options (Pio's checkboxes, in our words): refresh on click is the refresh-on-hover setting inverted; the
  // weight modes are C6's (U15) and the suit filter rows U7's.
  const gs::app::Settings& st = host_.settings();
  std::vector<gs::app::ViewOption> opts(4);
  opts[0].id = "browser.option:refresh_on_click";
  opts[0].title = "Update the tiles on click only";
  opts[0].tip = "When on, the combo tiles and the Combos tab change only when you click a hand, not while the "
                "pointer moves over the grid (Settings ▸ Data presentation)";
  opts[0].checked = !st.data.refresh_on_hover;
  const char* later[][2] = {
      {"Square size by weight", "Drawing each hand's square in proportion to its weight arrives in v0.2"},
      {"Normalize squares", "Scaling the squares to the largest weight arrives in v0.2"},
      {"Bar width by weight", "Drawing each hand's bar in proportion to its weight arrives in v0.2"}};
  for (int i = 0; i < 3; ++i) {
    opts[size_t(i + 1)].id = std::string("browser.option:later:") + std::to_string(i);
    opts[size_t(i + 1)].title = later[i][0];
    opts[size_t(i + 1)].tip = later[i][1];
    opts[size_t(i + 1)].enabled = false;
  }
  pk::sync(*options_, options(opts));
}

void BrowserViews::apply_node() {
  if (!ws_) return;
  const auto* s = snapshot();
  const gs::app::BrowserModel& bm = ws_->browser();
  const gs::app::NodeValues v = gs::app::node_values(s ? &s->node() : nullptr, bm.number_format(),
                                                     s ? s->grid.seat : -1, ws_->can("nav.refresh"),
                                                     gs::app::current_platform(),
                                                     s ? s->nav->line : gs::api::NodeHeaderVec{});
  std::vector<NodeSeatData> seats;
  for (const auto& x : v.seats)
    seats.push_back(NodeSeatData{str(x.name), x.acting, x.shown, str(x.combos), str(x.ev), str(x.ev_pot),
                                 str(x.equity), str(x.eqr)});
  pk::sync(*seats_, seats);
  // Board cards: the face in the deck's colours and the line box that dealt each (the picker's target).
  const bool four = host_.settings().appearance.four_colour_deck;
  const std::vector<int> boxes = gs::app::board_card_boxes(v.board_cards, bm.line_boxes());
  std::vector<BoardCardData> cards;
  for (size_t i = 0; i < v.board_cards.size(); ++i) {
    const int c = v.board_cards[i];
    BoardCardData d{};
    d.label = str(gs::app::card_face(c));
    d.color = pk::color(gs::app::suit_color(gs::app::card_suit(c), four));
    d.box = boxes[i];
    d.tip = str(gs::app::card_face(c) + (boxes[i] >= 0 ? ": click to choose another card here"
                                                       : ": part of the spot's board (tree-building tab)"));
    cards.push_back(d);
  }
  pk::sync(*board_cards_, cards);
  const ViewsBridge& b = bridge();
  b.set_node_has_node(v.has_node);
  b.set_node_heading(str(v.heading));
  b.set_node_board(str(v.board));
  b.set_node_pot(str(v.pot));
  b.set_node_pot_line(str(v.pot_line));
  b.set_node_stacks(str(v.stacks));
  b.set_node_stacks_line(str(v.stacks_line));
  b.set_node_to_act(str(v.to_act));
  b.set_node_ev_header(str(v.ev_header));
  b.set_node_strategy_note(str(v.strategy_note));
  b.set_node_values_note(str(v.values_note));
  b.set_node_values_state(int(v.state));
  b.set_refresh_enabled(v.refresh_enabled);
  b.set_refresh_tip(str(v.refresh_tip));
  b.set_node_description(str(v.description));
}

void BrowserViews::apply_snapshot() {
  if (!ws_) return;
  const auto* s = snapshot();
  const gs::app::BrowserModel& bm = ws_->browser();
  bridge().set_heading(
      str(s ? gs::app::grid_heading(s->grid, bm.view().mode, bm.view().units) : std::string()));
  apply_state();
  update_folded();
  apply_grid();
  apply_combo();
}

// ---- Grid, summary, heat legend, menus ---------------------------------------------------------------------

void BrowserViews::update_folded() {
  folded_.clear();
  const auto* s = snapshot();
  if (ws_ && s && host_.settings().data.show_folded_hands) {
    const auto& src = ws_->browser().source();
    if (src && initial_for_.lock() != src) {
      initial_ = gs::app::initial_weights(src->spot_json(), s->node().seats);
      initial_for_ = src;
    }
    const auto& seats = s->node().seats;
    const int seat = s->grid.seat >= 0 ? s->grid.seat : s->node().header.actor;
    for (size_t i = 0; i < seats.size() && i < initial_.size(); ++i)
      if (seats[i].index == seat) folded_ = gs::app::folded_classes(s->node(), seat, initial_[i]);
  }
  pk::sync(*outlined_, folded_);
}

void BrowserViews::apply_grid() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  static const GridModel kEmpty;
  const GridModel& g = s ? s->grid : kEmpty;
  // The filter names engine actions of one node: navigating elsewhere drops it.
  const std::string path = s ? s->node().header.path : std::string();
  if (path != filter_path_) {
    filter_.clear();
    filter_path_ = path;
  }
  const gs::app::FilterView fv = gs::app::filter_view(g, filter_);
  grid_.apply(g, fv);
  if (b.get_grid_columns() != g.columns) b.set_grid_columns(g.columns);
  grid_.set_selection(interaction_.selection);
  summary_.apply(g, fv, filter_);
  b.set_pinned_cell(interaction_.pinned);
  if (b.get_grid_focus_cell() != interaction_.focused) b.set_grid_focus_cell(interaction_.focused);
  if (s && gs::app::shows_heat_map(bm.view().mode)) {
    const gs::app::GridOptions o = bm.grid_options();
    heat_.apply(gs::app::heat_legend(gs::app::value_scale(s->node(), o), o.mode, o.format,
                                     double(s->node().header.pot)));
    b.set_heat_low(str(heat_.low));
    b.set_heat_mid(str(heat_.mid));
    b.set_heat_high(str(heat_.high));
    b.set_heat_description(str(heat_.description));
  }
  apply_menus();
}

void BrowserViews::apply_menus() {
  if (!ws_) return;
  const auto* s = snapshot();
  static const GridModel kEmpty;
  const auto items =
      gs::app::cell_menu(s ? s->grid : kEmpty, s ? &s->node() : nullptr, interaction_, s ? context_cell_ : -1, filter_);
  std::vector<MenuEntry> groups[3];
  for (const auto& it : items) {
    MenuEntry e{};
    e.id = str(it.id);
    e.title = str(it.title);
    e.enabled = it.enabled;
    groups[std::clamp(it.group, 0, 2)].push_back(e);
  }
  pk::sync(*menu_copy_, groups[0]);
  pk::sync(*menu_select_, groups[1]);
  pk::sync(*menu_later_, groups[2]);
}

void BrowserViews::cell_menu(std::string_view id) {
  host_.emit("cell-menu:" + std::string(id) + ":" + std::to_string(context_cell_));
  if (!ws_) return;
  const auto* s = snapshot();
  const int c = context_cell_;
  if (!s || c < 0 || c >= gs::app::kNumClasses) return;
  const gs::api::NodeView& node = s->node();
  const int seat = s->grid.seat >= 0 ? s->grid.seat : node.header.actor;
  const std::vector<int> targets = gs::app::menu_targets(interaction_, c);
  const std::string who = class_names(targets);
  if (id == "cell.copy_range" || id == "cell.copy_action_range") {
    const bool by_action = id == "cell.copy_action_range";
    const std::string text = gs::app::class_range_text(node, seat, targets, by_action ? filter_ : std::vector<int>{});
    if (text.empty()) {
      host_.status("Nothing of " + who + " is in the range here");
      return;
    }
    host_.copy(text, "range of " + who + (by_action ? " taking the filtered actions" : ""));
  } else if (id == "cell.copy_combos") {
    gs::app::ComboTableOptions o;
    o.sort = combo_sort_;
    o.descending = combo_descending_;
    o.band_order = ws_->browser().appearance().band_order;
    o.palette = ws_->browser().appearance().palette;
    o.format = ws_->browser().number_format();
    host_.copy(gs::app::combo_tables_tsv(node, seat, targets, o), "combos of " + who);
  } else if (id == "cell.pin") {
    if (interaction_.pinned == c)
      interaction_.pinned = -1;
    else
      interaction_.activate(c);
    apply_grid();
    apply_combo();
  } else if (id == "cell.select") {
    interaction_.click(c, true);
    apply_grid();
    apply_combo();
  } else if (id == "cell.clear_selection") {
    interaction_.selection.clear();
    apply_grid();
    apply_combo();
  } else {
    host_.status("That arrives in a later version");
  }
}

// The combo tiles and the Combos table of GridInteraction::detail_class().
void BrowserViews::apply_combo() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  static const gs::api::NodeView kNoNode;
  const gs::api::NodeView& node = s ? s->node() : kNoNode;
  const int seat = s ? (s->grid.seat >= 0 ? s->grid.seat : s->node().header.actor) : 0;
  const int cls = s ? interaction_.detail_class() : -1;

  // Tiles: a new class starts on its first page.
  if (cls != tiles_class_) {
    tiles_class_ = cls;
    tiles_page_ = 0;
  }
  gs::app::ComboTileOptions to;
  to.mode = bm.view().mode;
  to.band_order = bm.appearance().band_order;
  to.palette = bm.appearance().palette;
  to.format = bm.number_format();
  to.page = tiles_page_;
  if (s && gs::app::shows_heat_map(to.mode)) to.scale = gs::app::value_scale(node, bm.grid_options());
  const gs::app::ComboTiles tiles = gs::app::combo_tiles(node, seat, cls, to);
  tiles_page_ = tiles.page;
  const bool four = host_.settings().appearance.four_colour_deck;
  std::vector<ComboTileData> tv;
  for (const auto& t : tiles.tiles) {
    ComboTileData d{};
    d.high = str(gs::app::card_face(t.high));
    d.high_color = pk::color(gs::app::suit_color(gs::app::card_suit(t.high), four));
    d.low = str(gs::app::card_face(t.low));
    d.low_color = pk::color(gs::app::suit_color(gs::app::card_suit(t.low), four));
    d.state = t.state;
    d.status = str(t.status);
    std::vector<GridBandData> bands;
    for (const auto& x : t.bands) bands.push_back(band_data(x));
    d.bands = std::make_shared<slint::VectorModel<GridBandData>>(bands);
    d.heat = t.heat;
    d.fill = pk::color(t.fill);
    d.ink = pk::color(t.fill.legible_text());
    std::vector<slint::SharedString> lines;
    for (const auto& l : t.lines) lines.push_back(str(l));
    d.lines = std::make_shared<slint::VectorModel<slint::SharedString>>(lines);
    d.description = str(t.description);
    tv.push_back(d);
  }
  tiles_->set_vector(tv);
  b.set_tiles_title(str(tiles.title));
  b.set_tiles_pager(str(tiles.pager));
  b.set_tiles_empty_text(str(tiles.empty_text.empty() ? "Hover a hand in the grid" : tiles.empty_text));

  gs::app::ComboTableOptions o;
  o.sort = combo_sort_;
  o.descending = combo_descending_;
  o.band_order = bm.appearance().band_order;
  o.palette = bm.appearance().palette;
  o.format = bm.number_format();
  combo_table_ = gs::app::combo_table(node, seat, cls, o);
  if (!combo_.apply(combo_table_, combo_sort_, combo_descending_)) return;
  b.set_combo_title(str(combo_.title));
  b.set_combo_caption(str(combo_.caption));
  b.set_combo_empty_text(str(combo_.empty_text.empty() ? "Hover or click a hand in the grid" : combo_.empty_text));
  b.set_combo_class_row(combo_.class_row);
  b.set_combo_sort_column(combo_.sort_column);
  b.set_combo_sort_descending(combo_.descending);
}

void BrowserViews::escape() {
  // gui.md §2.12 Esc: unpin / focus cell / selection first, then the action filter.
  if (!interaction_.clear()) filter_.clear();
  apply_grid();
  apply_combo();
}

}  // namespace isolver
