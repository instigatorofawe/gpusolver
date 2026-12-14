#include "app/views.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <nlohmann/json.hpp>
#include <optional>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"
#include "app/line_view.hpp"
#include "app/preflop.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

constexpr Shortcut kAltPrimary(std::string_view key) { return {key, true, false, true, false}; }

std::string with_shortcut(const std::string& text, const std::string& shortcut) {
  return shortcut.empty() ? text : text + "  (" + shortcut + ")";
}

// A catalog command as a view option (title and shortcut from the catalog unless given).
ViewOption option(std::string_view id, std::string title, std::string tip, Platform p, bool checked) {
  ViewOption o;
  o.id = std::string(id);
  const Command* c = find_command(id);
  o.title = title.empty() && c ? std::string(c->title) : std::move(title);
  if (c && !c->shortcut.empty()) o.shortcut = shortcut_text(c->shortcut, p);
  o.tip = with_shortcut(tip.empty() ? o.title : tip, o.shortcut);
  o.checked = checked;
  return o;
}

// A feature-gated option: omitted until its feature switch is on (features.hpp).
ViewOption gated_option(std::string_view id, std::string title, std::string tip, Shortcut sc, Platform p,
                        bool checked = false) {
  ViewOption o;
  o.id = std::string(id);
  o.title = std::move(title);
  if (!sc.empty()) o.shortcut = shortcut_text(sc, p);
  o.tip = with_shortcut(tip.empty() ? o.title : tip, o.shortcut);
  o.checked = checked;
  return o;
}

std::string seat_label(const gs::api::SeatVec& seats, int seat, const char* fallback) {
  if (seat >= 0 && size_t(seat) < seats.size()) {
    const auto& s = seats[size_t(seat)];
    if (!s.role.empty() && !s.id.empty() && s.role != s.id) return s.role + " (" + s.id + ")";
    if (!s.role.empty()) return s.role;
    if (!s.id.empty()) return s.id;
  }
  return fallback;
}

const float* row(const gs::api::FloatVec& v, int r) { return hand_row(v, r); }

}  // namespace

// ---- VIEW column ---------------------------------------------------------------------------------------------

ViewColumn view_column(const ViewColumnInput& in) {
  const Platform p = in.platform;
  const ViewState& v = in.view;
  ViewColumn c;
  auto mode = [&](std::string_view id, ViewMode m, std::string tip) {
    c.modes.push_back(option(id, "", std::move(tip), p, v.mode == m));
  };
  mode("view.mode.strategy", ViewMode::kStrategy, "Strategy: each hand's action mix");
  mode("view.mode.strategy_ev", ViewMode::kStrategyEv, "Strategy with the hand's EV in the corner");
  mode("view.mode.ev", ViewMode::kEv, "EV heat map: chips the hand expects to win from the pot");
  mode("view.mode.equity", ViewMode::kEquity, "Equity heat map: showdown share against the opponent's range");
  if (feature_available(Feature::kEqrView))
    c.modes.push_back(gated_option("view.mode.eqr", "EQR", "Equity realisation: EV divided by (equity x pot)",
                                   kAltPrimary("Digit5"), p, v.mode == ViewMode::kEqr));
  mode("view.mode.range", ViewMode::kRange, "Range: weight in range at this node");
  if (feature_available(Feature::kCompareView))
    c.modes.push_back(gated_option("view.mode.compare_ev", "Compare", "Compare EV of two actions",
                                   kAltPrimary("Digit7"), p, v.mode == ViewMode::kCompareEv));

  using K = GridSelection::Kind;
  const bool actor = v.grid.kind != K::kSeat;
  c.players.push_back(option("view.grid.actor", "Actor", "Show the player to act", p, actor));
  if (in.seats.size() <= 2) {
    c.players.push_back(option("view.grid.oop", seat_label(in.seats, 0, "OOP"), "Show the out-of-position player",
                               p, v.grid.kind == K::kSeat && v.grid.seat == 0));
    c.players.push_back(option("view.grid.ip", seat_label(in.seats, 1, "IP"), "Show the in-position player", p,
                               v.grid.kind == K::kSeat && v.grid.seat == 1));
  } else {  // MC7: one entry per seat (the seat list replaces OOP / IP)
    for (size_t s = 0; s < in.seats.size(); ++s)
      c.players.push_back(option("view.grid.seat:" + std::to_string(s), seat_label(in.seats, int(s), "Seat"),
                                 "Show " + seat_label(in.seats, int(s), "this seat"), p,
                                 v.grid.kind == K::kSeat && v.grid.seat == int(s)));
  }
  if (feature_available(Feature::kDoubleGrid))
    c.players.push_back(gated_option("view.double_grid", "Double Grid",
                                     in.seats.size() <= 2 ? "Show both seats side by side"
                                                          : "Show the player to act and one opponent (the seat "
                                                            "chosen above, else the next one in the hand)",
                                     kAltPrimary("G"), p, v.is_double_grid()));
  if (const Command* cyc = find_command("view.double_grid"); cyc && cyc->available())
    c.player_cycle = shortcut_text(cyc->shortcut, p);

  c.units.push_back(option("view.units.chips", "chips", "Amounts and EVs in chips", p, v.units == Units::kChips));
  c.units.push_back(
      option("view.units.pct", "% pot", "Amounts and EVs in % of the pot", p, v.units == Units::kPotPercent));
  c.units.push_back(option("view.units.bb", "bb", "Amounts and EVs in big blinds", p, v.units == Units::kBigBlinds));
  if (const Command* cyc = find_command("view.units")) {
    c.units_cycle = shortcut_text(cyc->shortcut, p);
    if (!cyc->browser_key.empty()) c.units_cycle += ", " + std::string(cyc->browser_key);
  }

  if (feature_available(Feature::kRealFrequency)) {
    c.freqs.push_back(gated_option("view.freq.combo", "combo", "Combo-weighted frequencies", {}, p,
                                   in.frequency_mode == FrequencyMode::kCombo));
    c.freqs.push_back(gated_option("view.freq.real", "real", "Card-removal-weighted (real) frequencies", {}, p,
                                   in.frequency_mode == FrequencyMode::kReal));
  }

  c.folded = option("view.folded_hands", "Folded hands",
                    "Outline the hands that were in the starting range but folded earlier on the line", p,
                    in.show_folded_hands);
  return c;
}

// ---- Select data to display --------------------------------------------------------------------------------

namespace {
constexpr std::string_view kDataPrefix = "view.data:";
struct DataKind {
  std::string_view key;
  ViewMode mode;
  const char* title;  // the button's short label (the reference product's 3.8 labels)
  const char* name;   // the long name, in the tooltip
};
constexpr DataKind kSeatData[] = {{"range", ViewMode::kRange, "Range", "Range"},
                                  {"equity", ViewMode::kEquity, "Eq", "Equity"},
                                  {"ev", ViewMode::kEv, "EV", "EV"}};
}  // namespace

DataButtons data_buttons(const ViewState& v, const gs::api::SeatVec& seats, int actor, Platform p,
                         const std::vector<int>* only) {
  DataButtons d;
  auto top = [&](std::string_view key, std::string_view mode_cmd, ViewMode, std::string tip) {
    ViewOption o = option(mode_cmd, "", std::move(tip), p, false);
    o.id = std::string(kDataPrefix) + std::string(key);
    o.checked = data_button_on(v, o.id, actor, seats.size());
    d.strategy.push_back(std::move(o));
  };
  top("strategy", "view.mode.strategy", ViewMode::kStrategy, "Strategy of the player to act: each hand's action mix");
  top("strategy_ev", "view.mode.strategy_ev", ViewMode::kStrategyEv,
      "Strategy of the player to act, with each hand's EV");
  if (feature_available(Feature::kStrategyReact)) {
    const std::string id = std::string(kDataPrefix) + "strategy_react";
    d.strategy.push_back(gated_option(id, "S+R",
                                      "Strategy+React: hero's strategy split by the opponent's response", {}, p,
                                      data_button_on(v, id, actor, seats.size())));
  }
  if (feature_available(Feature::kCompareView)) {
    const std::string id = std::string(kDataPrefix) + "compare";
    d.strategy.push_back(gated_option(id, "Compare", "Compare the EV of two actions", kAltPrimary("Digit7"), p,
                                      data_button_on(v, id, actor, seats.size())));
  }

  for (size_t s = 0; s < seats.size(); ++s) {
    if (only && std::find(only->begin(), only->end(), int(s)) == only->end()) continue;
    DataRow r;
    r.seat = int(s);
    r.label = seat_label(seats, int(s), "Seat");
    for (const DataKind& k : kSeatData) {
      ViewOption o;
      o.id = std::string(kDataPrefix) + std::string(k.key) + ":" + std::to_string(s);
      o.title = k.title;
      o.checked = data_button_on(v, o.id, actor, seats.size());
      o.tip = std::string(k.name) + " of " + r.label + " as a heat map";
      r.buttons.push_back(std::move(o));
    }
    if (feature_available(Feature::kBlockersView))
      r.buttons.push_back(gated_option(std::string(kDataPrefix) + "blockers:" + std::to_string(s), "Blockers",
                                       "Blockers of " + r.label, {}, p));
    d.seats.push_back(std::move(r));
  }
  return d;
}

std::optional<ViewState> data_button_view(const ViewState& view, std::string_view id, size_t num_seats) {
  if (!id.starts_with(kDataPrefix)) return std::nullopt;
  id.remove_prefix(kDataPrefix.size());
  ViewState v = view;
  if (id == "strategy" || id == "strategy_ev") {
    v.mode = id == "strategy" ? ViewMode::kStrategy : ViewMode::kStrategyEv;
    v.grid = {};
    return v;
  }
  if (id == "strategy_react" && feature_available(Feature::kStrategyReact)) {
    v.mode = ViewMode::kStrategyReact;
    v.grid = {};
    return v;
  }
  if (id == "compare" && feature_available(Feature::kCompareView)) {
    v.mode = ViewMode::kCompareEv;
    v.grid = {};
    return v;
  }
  const size_t colon = id.find(':');
  if (colon == std::string_view::npos) return std::nullopt;
  const std::string_view key = id.substr(0, colon), num = id.substr(colon + 1);
  if (num.empty() || num.size() > 3 || num.find_first_not_of("0123456789") != std::string_view::npos)
    return std::nullopt;
  const size_t seat = size_t(std::stoi(std::string(num)));
  if (seat >= num_seats) return std::nullopt;
  for (const DataKind& k : kSeatData) {
    if (k.key != key) continue;
    v.mode = k.mode;
    v.grid = {GridSelection::Kind::kSeat, int(seat)};
    return v;
  }
  return std::nullopt;
}

bool data_button_on(const ViewState& view, std::string_view id, int actor, size_t num_seats) {
  const std::optional<ViewState> to = data_button_view(view, id, num_seats);
  if (!to || to->mode != view.mode) return false;
  if (view.is_double_grid()) return true;  // U8: one data selection applies to every player's grid
  return to->grid.resolve(actor) == view.grid.resolve(actor);
}

std::vector<ViewOption> view_options(const Settings& st, std::optional<CellFill> cell_fill,
                                     std::optional<bool> normalize_weights) {
  std::vector<ViewOption> opts(1);
  opts[0].id = "browser.option:refresh_on_click";
  opts[0].title = "Update the tiles on click only";
  opts[0].tip =
      "When on, the combo tiles and the Combos tab change only when you click a hand, not while the "
      "pointer moves over the grid (Settings ▸ Data presentation)";
  opts[0].checked = !st.data.refresh_on_hover;
  if (feature_available(Feature::kWeightModes)) {
    static constexpr const char* kWeights[][2] = {
        {"Square size by weight", "Draw each hand's square in proportion to its weight"},
        {"Normalize squares", "Scale the squares to the largest weight"},
        {"Bar width by weight", "Draw each hand's bar in proportion to its weight"}};
    const CellFill fill = cell_fill.value_or(st.appearance.cell_fill);
    const bool norm = normalize_weights.value_or(st.appearance.normalize_weights);
    const bool checked[3] = {fill == CellFill::kSquareSize, norm, fill == CellFill::kBarWidth};
    for (size_t i = 0; i < std::size(kWeights); ++i) {
      ViewOption o;
      o.id = "browser.option:weight:" + std::to_string(i);
      o.title = kWeights[i][0];
      o.tip = kWeights[i][1];
      o.checked = checked[i];
      opts.push_back(std::move(o));
    }
  }
  return opts;
}

// ---- NODE values ---------------------------------------------------------------------------------------------

std::vector<int64_t> street_chips(const gs::api::NodeHeaderVec& line) {
  if (line.empty()) return {};
  const gs::api::NodeHeader& h = line.back();
  const gs::api::NodeHeader* start = &line.front();
  bool dealt = false;
  for (size_t i = line.size(); i-- > 0;)
    if (line[i].kind == gs::api::NodeKind::kChance) {
      start = &line[i];
      dealt = true;
      break;
    }
  // MC7: on a preflop-rooted line with no deal yet the street is preflop, whose bets include the blinds the
  // root's header already counts as committed: no baseline (a postflop root's committed chips are dead money
  // from earlier streets).
  const bool preflop_street = !dealt && line.front().street == gs::api::Street::kPreflop;
  std::vector<int64_t> out(h.committed.size(), 0);
  for (size_t s = 0; s < out.size(); ++s) {
    const int64_t base = preflop_street || s >= start->committed.size() ? 0 : start->committed[s];
    out[s] = std::max<int64_t>(0, h.committed[s] - base);
  }
  return out;
}

std::string game_label_for(std::string_view variant, std::string_view limit) {
  const std::string_view v = variant.empty() ? std::string_view("nlhe") : variant;
  const std::string_view l = limit.empty() ? (v == "nlhe" ? std::string_view("nl") : std::string_view("pl")) : limit;
  if (v == "nlhe" && l == "nl") return "";
  std::string vname;
  if (v == "plo4")
    vname = "PLO4";
  else if (v == "plo5")
    vname = "PLO5";
  else if (v == "plo6")
    vname = "PLO6";
  else if (v == "nlhe")
    vname = "NLHE";
  else {
    vname = std::string(v);
    for (char& c : vname) c = char(std::toupper(static_cast<unsigned char>(c)));
  }
  const std::string lname = l == "pl" ? "pot-limit" : "no-limit";
  return vname + " · " + lname;
}

std::string game_label_for_spot(std::string_view spot_or_doc_json) {
  if (spot_or_doc_json.empty()) return "";
  return game_label_for(spot_variant(spot_or_doc_json), spot_limit(spot_or_doc_json));
}

std::string hand_noun(bool is_omaha, bool plural, bool capitalized) {
  if (is_omaha) return plural ? (capitalized ? "Hands" : "hands") : (capitalized ? "Hand" : "hand");
  return plural ? (capitalized ? "Combos" : "combos") : (capitalized ? "Combo" : "combo");
}

NodeValues node_values(const gs::api::NodeView* node, const NumberFormat& f, int shown_seat, bool can_refresh,
                       Platform platform, const gs::api::NodeHeaderVec& line, std::string_view game_label,
                       bool is_omaha) {
  NodeValues v;
  v.game_label = std::string(game_label);
  const Command* refresh = find_command("nav.refresh");
  const std::string sc = refresh ? shortcut_text(refresh->shortcut, platform) : std::string();
  v.refresh_tip = with_shortcut("Refresh Values: a value pass at the current iteration", sc);
  v.ev_header = f.units == Units::kChips ? "EV" : f.units == Units::kPotPercent ? "EV (% pot)" : "EV (bb)";
  v.refresh_enabled = can_refresh;
  if (!node || !node->status.ok() || node->seats.empty()) {
    v.values_note = node ? "no node" : "";
    return v;
  }
  const gs::api::NodeView& n = *node;
  const auto& h = n.header;
  v.has_node = true;
  // Board, pot, stacks and who acts: the core's node panel (line_view.hpp) formats them.
  const NodePanel panel = build_node_panel(n, f, NodeIdForm::kCanonical);
  v.board = panel.board;
  v.pot = panel.pot;
  v.stacks = panel.stacks;
  v.to_act = panel.to_act;
  v.heading = h.kind == gs::api::NodeKind::kDecision ? seat_label(n.seats, h.actor, "Seat") + " Decision"
                                                     : panel.to_act;
  v.board_cards.assign(h.board.begin(), h.board.end());
  // "Pot 73 (OOP 0 · IP 18)": the pot, then each seat's chips in front on this street (Pio's per-seat
  // numbers), not the totals since the root (NodeHeader::committed).
  v.pot_line = "Pot " + panel.pot;
  // UA1 (unified_app.md §3.2): at a postflop node of an N-seat solution the panels list the two live seats only.
  const std::vector<int> listed = panel_seats(n);
  const std::vector<int64_t> chips =
      !line.empty() && line.back().path == h.path ? street_chips(line) : std::vector<int64_t>{};
  if (!chips.empty()) {
    v.pot_line += " (";
    bool first = true;
    for (const int s : listed)
      if (size_t(s) < chips.size()) {
        v.pot_line += (first ? "" : " · ") + seat_name(n.seats, s) + " " + f.amount(double(chips[size_t(s)]), double(h.pot));
        first = false;
      }
    v.pot_line += ")";
  }
  v.stacks_line = "Stacks";
  {
    bool first = true;
    for (const int s : listed)
      if (size_t(s) < h.stacks.size()) {
        v.stacks_line += (first ? " " : " · ") + seat_name(n.seats, s) + " " + f.amount(double(h.stacks[size_t(s)]), double(h.pot));
        first = false;
      }
  }

  const double pot = double(h.pot);
  bool any_ev = false;  // equity needs no value pass (nodeview.md §5), so only EVs count as values
  for (const int si : listed) {
    const size_t s = size_t(si);
    NodeSeatValues sv;
    sv.name = seat_label(n.seats, int(s), "Seat");
    if (folded_in_pot(n, si)) sv.name += " (folded)";  // UA4: a 3-way pot keeps its folded seat, equity 0
    sv.acting = h.kind == gs::api::NodeKind::kDecision && h.actor == int(s);
    sv.shown = int(s) == shown_seat;
    const RangeSummary sum = range_summary(n, int(s));
    const double combos = s < n.seat_combos.size() ? n.seat_combos[s] : sum.combos;
    sv.combos = NumberFormat::fixed(combos, 1);
    const std::optional<double> ev = s < n.seat_ev.size() ? std::optional<double>(n.seat_ev[s]) : sum.ev;
    const std::optional<double> eq = s < n.seat_equity.size() ? std::optional<double>(n.seat_equity[s]) : sum.equity;
    const std::optional<double> eqr = s < n.seat_eqr.size() ? std::optional<double>(n.seat_eqr[s]) : sum.eqr;
    if (ev && std::isfinite(*ev)) {
      sv.ev = f.ev_pm(*ev, sum.ev_se, pot);  // MC19: "3.2 bb ±0.05 bb" when the node serves errors
      sv.ev_pot = pot > 0 ? NumberFormat::percent(*ev / pot) : "";
      any_ev = true;
    }
    if (eq && std::isfinite(*eq)) sv.equity = NumberFormat::percent(*eq);
    if (eqr && std::isfinite(*eqr)) sv.eqr = NumberFormat::percent(*eqr, 0);
    v.seats.push_back(std::move(sv));
  }

  v.strategy_note = "strategy @ it " + NumberFormat::thousands(int64_t(n.iteration));
  // UA4 (gui_contracts.md §4.21): a node in a 3-way pot carries its badge in the node panel ("≈ abstracted · ≈ estimates
  // (sampled) · 3-way pot"), in standalone 3-way solves too (they have no seat strip).
  if (three_way_pot(n)) v.strategy_note = node_badge(n) + " · " + v.strategy_note;
  // PL7b (plo_ui.md §8): PLO abstracted blueprint nodes carry the "≈ abstracted" badge beside the game label.
  if (is_omaha && n.flags.abstracted) v.badge = "≈ abstracted";
  if (n.iteration == 0 && n.values_iteration == 0) {
    v.state = ValuesState::kUnsolved;
    v.values_note = "not solved yet";
  } else if (n.values_iteration == 0 && !(n.values_estimated && any_ev)) {
    // values_iteration 0 = no pass yet (nodeview.md §6), whatever equity the node already shows. Only an
    // approximate evaluator may report values without a pass.
    v.state = ValuesState::kNone;
    v.values_note = "no values yet: Refresh computes them";
  } else {
    const std::string at = "values @ it " + NumberFormat::thousands(int64_t(n.values_iteration));
    if (n.values_estimated) {
      v.state = ValuesState::kEstimated;
      v.values_note = "≈ " + at + " (estimated)";
    } else if (n.values_stale || n.values_iteration < n.iteration) {
      v.state = ValuesState::kStale;
      v.values_note = at + " (stale)";
    } else {
      v.state = ValuesState::kCurrent;
      v.values_note = at;
    }
  }
  v.description = v.to_act + ", board " + v.board + ", pot " + v.pot;
  const std::string noun = hand_noun(is_omaha, true, false);
  for (const auto& s : v.seats) {
    v.description += "; " + s.name + " " + s.combos + " " + noun;
    if (!s.ev.empty()) v.description += ", " + v.ev_header + " " + s.ev;
    if (!s.equity.empty()) v.description += ", equity " + s.equity;
  }
  v.description += "; " + v.values_note;
  return v;
}

std::vector<std::string> suit_filter_rows(int hand_cards) {
  static constexpr const char* kOrdinal[] = {"1st", "2nd", "3rd", "4th", "5th", "6th"};
  std::vector<std::string> out;
  for (int i = 0; i < hand_cards && i < 6; ++i) out.push_back(std::string(kOrdinal[i]) + " card");
  return out;
}

std::vector<int> board_card_boxes(const std::vector<int>& board, const std::vector<LineBox>& line) {
  std::vector<int> out(board.size(), -1);
  for (size_t i = 0; i < board.size(); ++i)
    for (size_t b = 0; b < line.size(); ++b)
      if (line[b].kind == LineBox::Kind::kChance &&
          (line[b].card_index == board[i] ||
           std::find(line[b].cards.begin(), line[b].cards.end(), board[i]) != line[b].cards.end()))  // UA1: a flop
        out[i] = int(b);
  return out;
}

std::string node_link(const std::string& solution_id, const std::string& file_hint, const std::string& path) {
  if (solution_id.empty()) return "";
  auto enc = [](const std::string& v) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string o;
    for (const unsigned char c : v) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':')
        o += char(c);
      else
        o += '%', o += kHex[c >> 4], o += kHex[c & 15];
    }
    return o;
  };
  std::string link = "isolver://open?sol=" + enc(solution_id);
  if (!file_hint.empty()) link += "&file=" + enc(file_hint);
  return link + "&path=" + enc(path.empty() ? "-" : path);
}

// ---- Grid heading ---------------------------------------------------------------------------------------------

std::string grid_heading(const GridModel& g, ViewMode mode, Units units, FrequencyMode freq) {
  if (g.cells.empty()) return "";
  std::string t = g.title + "   @ it " + NumberFormat::thousands(int64_t(g.iteration));
  if (mode == ViewMode::kStrategyEv || mode == ViewMode::kEv || mode == ViewMode::kCompareEv)
    t += units == Units::kChips ? "   EV in chips" : units == Units::kPotPercent ? "   EV in % pot" : "   EV in bb";
  if (freq == FrequencyMode::kReal && !shows_heat_map(mode)) t += "   real freq";
  return t;
}

// ---- Cell context menu ----------------------------------------------------------------------------------------

std::vector<int> menu_targets(const GridInteraction& interaction, int cls) {
  if (cls < 0 || cls >= kNumClasses) return {};
  if (interaction.is_selected(cls) && interaction.selection.size() > 1) return interaction.selection;
  return {cls};
}

std::vector<CellMenuItem> cell_menu(const GridModel& grid, const gs::api::NodeView* node,
                                    const GridInteraction& interaction, int cls, const ActionFilter& filter) {
  std::vector<CellMenuItem> m;
  const bool valid = cls >= 0 && cls < kNumClasses && size_t(cls) < grid.cells.size();
  const std::vector<int> targets = valid ? menu_targets(interaction, cls) : std::vector<int>{};
  const std::string name = valid ? grid.cells[size_t(cls)].label : "Hand";
  const std::string what = targets.size() > 1 ? std::to_string(targets.size()) + " Selected Hands" : name;
  bool any_in_range = false;
  for (const int k : targets)
    any_in_range |= size_t(k) < grid.cells.size() && grid.cells[size_t(k)].state == CellState::kInRange;

  m.push_back({"cell.copy_range", "Copy Range of " + what + " (range text)", any_in_range && node, 0});
  if (!filter.empty() && grid.actor_shown) {
    std::string acts;
    for (const auto& chip : grid.actions) {
      bool match = std::find(filter.begin(), filter.end(), chip.action) != filter.end();
      if (!match) {
        for (const int a : chip.group_actions)
          if (std::find(filter.begin(), filter.end(), a) != filter.end()) match = true;
      }
      if (match) acts += (acts.empty() ? "" : " or ") + chip.label;
    }
    m.push_back({"cell.copy_action_range", "Copy Range of " + what + " Taking " + acts, any_in_range && node, 0});
  }
  m.push_back({"cell.copy_combos", "Copy Combos of " + what + " (table)", valid && node, 0});
  const std::string seat_who = node ? seat_label(node->seats, grid.seat, "Player") : std::string("Player");
  m.push_back({"cell.copy_seat_range", "Copy Full Range (" + seat_who + ")", valid && node && grid.combos > 0, 0});

  const bool pinned = valid && interaction.pinned == cls;
  m.push_back({"cell.pin", (pinned ? "Unpin " : "Pin ") + name, valid, 1});
  const bool selected = valid && interaction.is_selected(cls);
  m.push_back({"cell.select", selected ? "Remove " + name + " from Selection" : "Add " + name + " to Selection",
               valid, 1});
  m.push_back({"cell.clear_selection", "Clear Selection", !interaction.selection.empty(), 1});

  m.push_back({"cell.range_explorer", "Show " + what + " in Range Explorer", any_in_range && node, 2});
  if (feature_available(Feature::kNodeLocking)) m.push_back({"cell.lock", "Lock Strategy…", valid && node, 2});
  return m;
}

std::string class_range_text(const gs::api::NodeView& node, int seat, const std::vector<int>& classes,
                             const std::vector<int>& actions, const std::vector<uint8_t>* mask) {
  const float* reach = row(node.reach, seat);
  if (!reach) return "";
  if (mask && mask->size() != size_t(kNumCombos)) mask = nullptr;
  const int na = int(node.header.actions.size());
  const bool by_action = !actions.empty();
  if (by_action && (node.header.actor != seat || node.strategy.size() != size_t(na) * size_t(kNumCombos))) return "";
  gs::api::FloatVec w(size_t(kNumCombos), 0.0f);
  bool any = false;
  for (const int k : classes) {
    if (k < 0 || k >= kNumClasses) continue;
    const HandClassInfo& info = class_table()[size_t(k)];
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (mask && !(*mask)[size_t(c)]) continue;
      double x = reach[c];
      if (by_action) {
        double s = 0;
        for (const int a : actions)
          if (a >= 0 && a < na) s += node.strategy[size_t(a) * size_t(kNumCombos) + size_t(c)];
        x *= s;
      }
      if (x > 1e-6) {
        w[size_t(c)] = float(std::min(1.0, x));
        any = true;
      }
    }
  }
  return any ? gs::api::format_range(w) : std::string();
}

std::string seat_range_text(const gs::api::NodeView& node, int seat, const std::vector<int>& actions,
                            const std::vector<uint8_t>* mask) {
  std::vector<int> all(static_cast<size_t>(kNumClasses));
  for (int k = 0; k < kNumClasses; ++k) all[size_t(k)] = k;
  return class_range_text(node, seat, all, actions, mask);
}

std::string combo_tables_tsv(const gs::api::NodeView& node, int seat, const std::vector<int>& classes,
                             const ComboTableOptions& options) {
  std::vector<ComboTable> tables;
  for (const int k : classes) {
    ComboTable t = combo_table(node, seat, k, options);
    if (!t.rows.empty()) tables.push_back(std::move(t));
  }
  if (tables.empty()) return "";
  if (tables.size() == 1 && classes.size() == 1) return combo_table_tsv(tables.front());
  // One header for every block. The column sets differ between classes: per-action EV columns exist only
  // for a class with a present combo that has action values. The widest set holds every other one (the
  // same actions in the same order), so it is the header, and each row's values go under their own column
  // names, empty where a class has none.
  const ComboTable* widest = &tables.front();
  for (const auto& t : tables)
    if (t.columns.size() > widest->columns.size()) widest = &t;
  const std::vector<std::string>& columns = widest->columns;
  std::string out = "class\tcombo";
  for (const auto& c : columns) out += "\t" + c;
  out += "\n";
  for (const auto& t : tables) {
    std::vector<int> index(columns.size(), -1);
    for (size_t c = 0; c < columns.size(); ++c)
      for (size_t i = 0; i < t.columns.size(); ++i)
        if (t.columns[i] == columns[c]) index[c] = int(i);
    auto line = [&](const ComboTable::Row& r) {
      out += t.title + "\t" + r.name;
      for (const int i : index) out += "\t" + (i >= 0 && size_t(i) < r.values.size() ? r.values[size_t(i)] : "");
      if (!r.status.empty()) out += "\t" + r.status;
      out += "\n";
    };
    for (const auto& r : t.rows) line(r);
    line(t.class_row);
  }
  return out;
}

// ---- Show folded hands -----------------------------------------------------------------------------------------

std::vector<std::vector<float>> initial_weights(const std::string& spot_json, const gs::api::SeatVec& seats) {
  std::vector<std::vector<float>> out(seats.size());
  const nlohmann::json doc = nlohmann::json::parse(spot_json, nullptr, false);
  if (!doc.is_object()) return out;
  const nlohmann::json* spot = &doc;
  if (doc.contains("spot") && doc["spot"].is_object()) spot = &doc["spot"];
  const auto it = spot->find("seats");  // gs.spot/2: seats[].range
  if (it == spot->end() || !it->is_array()) return out;
  for (size_t s = 0; s < seats.size(); ++s) {
    const nlohmann::json* seat = nullptr;
    for (const auto& x : *it)
      if (x.is_object() && x.value("id", std::string()) == seats[s].id) seat = &x;
    if (!seat) continue;
    const auto r = seat->find("range");
    if (r == seat->end() || !r->is_string()) continue;
    gs::api::RangeParse p = gs::api::parse_range(r->get<std::string>());
    if (p.status.ok() && p.weights.size() == size_t(kNumCombos)) out[s] = std::move(p.weights);
  }
  return out;
}

std::vector<int> folded_classes(const gs::api::NodeView& node, int seat, const std::vector<float>& initial) {
  std::vector<int> out;
  if (initial.size() != size_t(kNumCombos)) return out;
  const float* reach = row(node.reach, seat);
  if (!reach) return out;
  const CardMask board = board_mask(node.header.board);
  for (int k = 0; k < kNumClasses; ++k) {
    const HandClassInfo& info = class_table()[size_t(k)];
    bool started = false, alive = false;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (combo_mask(c) & board) continue;
      started |= initial[size_t(c)] > 0;
      alive |= reach[c] > 0;
    }
    if (started && !alive) out.push_back(k);
  }
  return out;
}

// ---- Dock ------------------------------------------------------------------------------------------------------

std::vector<DockTab> dock_tabs(bool is_omaha) {
  return {{"dock.range_explorer", "Range Explorer",
           "The ranges by made hand, draw, equity, EV and your own groups; click rows to filter the hands", true},
          {"dock.combos", hand_noun(is_omaha, true, true),
           is_omaha ? "Paged per-hand table of the hovered or pinned group: strategy, EV, equity, weight"
                    : "Every combo of the hovered or pinned hand: strategy, EV, equity, weight",
           true}};
}

}  // namespace gs::app
