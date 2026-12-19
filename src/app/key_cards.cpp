#include "app/key_cards.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

#include "app/cards.hpp"
#include "app/format.hpp"
#include "app/hand_table_model.hpp"
#include "app/pk_cards.hpp"
#include "app/plo_browser.hpp"
#include "app/size_group.hpp"
#include "app/views.hpp"

namespace gs::app {

namespace {

using gs::api::HandTableField;
using gs::api::HandTablePage;
using gs::api::HandTableQuery;
using gs::api::HandTableRow;
using gs::api::NodeView;

constexpr int kSuitDown[kKeyCardRows] = {3, 2, 1, 0};  // ♠ ♥ ♦ ♣ (card suit numbers)

// The mean a value view shows for a row (nullopt: not available), the unit-free form the corner compares.
std::optional<double> mean_of(const HandTableRow& r, ViewMode mode, uint32_t avail, int ca, int cb) {
  if (mode == ViewMode::kStrategyEv) mode = ViewMode::kEv;
  return group_row_value(r, mode, avail, ca, cb, 0.0);
}

}  // namespace

int key_card_cell(int card) {
  if (card < 0 || card >= kNumCards) return -1;
  const int row = 3 - card_suit(card);
  const int col = 12 - card_rank(card);
  return row * kKeyCardColumns + col;
}

int key_card_of_cell(int cell) {
  if (cell < 0 || cell >= kKeyCardCells) return -1;
  const int row = cell / kKeyCardColumns, col = cell % kKeyCardColumns;
  return make_card(12 - col, kSuitDown[row]);
}

std::string key_card_row_key(int card) { return "holds:" + card_name(card); }

std::optional<int> key_card_of_key(std::string_view key) {
  const size_t slash = key.rfind('/');
  if (slash != std::string_view::npos) key = key.substr(slash + 1);
  if (!key.starts_with("holds:")) return std::nullopt;
  const std::string_view v = key.substr(6);
  if (v.size() != 2) return std::nullopt;
  return parse_card(v);
}

std::string key_card_tip(int card) { return "Hands holding " + card_face(card); }

std::string key_card_filter_text(int card, int hand_cards, bool holding) {
  if (card < 0 || card >= kNumCards || hand_cards < 1) return "";
  const std::string hand = "{" + card_name(card) + std::string(size_t(hand_cards - 1), '*') + "}";
  return holding ? hand : "!" + hand;
}

FilterSet with_key_card(const FilterSet& f, int card, int hand_cards, bool holding, const std::string& variant,
                        const CustomGroups& custom) {
  const std::string term = key_card_filter_text(card, hand_cards, holding);
  if (term.empty()) return f;
  std::string cur;
  if (!f.picks.empty()) {
    std::string err;
    cur = plo_picks_expression(f.picks, &err, custom, variant);
    if (!err.empty()) cur.clear();
  } else {
    cur = f.typed;
  }
  const auto blank = [](unsigned char ch) { return std::isspace(ch) != 0; };
  while (!cur.empty() && blank(static_cast<unsigned char>(cur.back()))) cur.pop_back();
  size_t lead = 0;
  while (lead < cur.size() && blank(static_cast<unsigned char>(cur[lead]))) ++lead;
  cur.erase(0, lead);
  if (cur == term || (cur.size() > term.size() + 4 && cur.ends_with(" && " + term))) return f;
  return with_typed(f, cur.empty() ? term : "(" + cur + ") && " + term);
}

HandTableQuery key_cards_query(const std::string& path, int seat, const std::string& filter, uint32_t fields,
                               uint64_t epoch) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {"holds"};
  q.filter = filter;
  q.sort_key = "label";
  q.descending = false;
  q.offset = 0;
  q.limit = kKeyCardCells;
  q.fields = fields;
  q.epoch = epoch;
  return q;
}

std::vector<int> key_cards_corner_actions(const NodeView& node, const ActionFilter& action_filter) {
  const int na = int(node.header.actions.size());
  std::vector<int> out;
  for (const int a : action_filter)
    if (a >= 0 && a < na && std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
  if (!out.empty() || na == 0) return out;
  const auto perm = band_permutation(node.header.actions, BandOrder::kAggressiveFirst);
  if (!perm.empty()) out.push_back(perm.front());
  return out;
}

std::string signed_points_text(double delta_fraction) {
  const long pts = std::lround(delta_fraction * 100.0);
  if (pts > 0) return "+" + std::to_string(pts);
  if (pts < 0) return "\xE2\x88\x92" + std::to_string(-pts);  // −
  return "0";
}

KeyCardsGrid build_key_cards_grid(const NodeView& node, const HandTablePage& page, const GridOptions& o, int seat,
                                  const ActionFilter& action_filter) {
  KeyCardsGrid out;
  GridModel& g = out.grid;
  if (node.seats.empty()) return out;
  if (seat < 0 || size_t(seat) >= node.seats.size()) seat = node.header.actor >= 0 ? node.header.actor : 0;
  g.seat = seat;
  g.iteration = node.iteration;
  g.columns = kKeyCardColumns;
  g.cells.resize(kKeyCardCells);
  g.cell_keys.resize(kKeyCardCells);
  g.cell_tips.resize(kKeyCardCells);
  for (int r = 0; r < kKeyCardRows; ++r) g.row_labels.push_back(suit_symbol(kSuitDown[r]));
  for (int c = 0; c < kKeyCardColumns; ++c) g.col_labels.push_back(std::string(1, rank_char(12 - c)));
  g.actor_shown =
      node.header.actor == seat && !node.header.actions.empty() && (page.available & uint32_t(HandTableField::kFreq));

  const CardMask dead = board_mask(node.header.board);
  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  for (int k = 0; k < kKeyCardCells; ++k) {
    const int card = key_card_of_cell(k);
    GridCell& c = g.cells[size_t(k)];
    c.cls = k;
    c.label = card_face(card);
    c.background = grey;
    c.text_color = Rgb{1, 1, 1};
    const bool on_board = (dead >> card) & 1u;
    c.state = on_board ? CellState::kBlocked : CellState::kNotInRange;
    g.cell_tips[size_t(k)] = on_board ? card_face(card) + ": on the board" : key_card_tip(card);
  }

  const auto groups = group_actions(node.header.actions, o.palette, o.band_order, o.size_grouping, o.format,
                                    o.bucket_edges);
  const double pot = double(node.header.pot);
  const bool value_mode = shows_heat_map(o.mode);
  const auto [ca, cb] =
      o.mode == ViewMode::kCompareEv ? resolve_compare_actions(node, o) : std::pair<int, int>{-1, -1};
  g.compare_a = ca;
  g.compare_b = cb;
  if (g.actor_shown && !value_mode)
    for (const auto& grp : groups)
      g.numbers_sample +=
          (g.numbers_sample.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(0.0, 2);

  // The whole range the corner compares against: the query's totals (same seat and filter).
  const HandTableRow& whole = page.totals;
  double total_reach = whole.reach;
  double max_reach = 0.0;
  for (const auto& r : page.rows) max_reach = std::max(max_reach, r.reach);
  if (!(total_reach > 0))
    for (const auto& r : page.rows) total_reach += r.reach;
  g.combos = total_reach;

  if (value_mode) {
    if (o.scale_override) {
      out.scale = *o.scale_override;
    } else {
      std::vector<double> vals;
      for (const auto& r : page.rows) {
        if (r.hands == 0 || !(r.reach > 0)) continue;
        if (auto v = group_row_value(r, o.mode, page.available, ca, cb, total_reach)) vals.push_back(*v);
      }
      const double range_ev =
          (page.available & uint32_t(HandTableField::kEv)) && std::isfinite(whole.ev) ? whole.ev : 0.0;
      out.scale = value_heat_scale(o.mode, vals, range_ev, pot, o.palette.heat);
    }
  }

  out.corner_actions = key_cards_corner_actions(node, action_filter);
  auto chosen_freq = [&](const HandTableRow& r) -> std::optional<double> {
    if (out.corner_actions.empty() || r.freq.empty()) return std::nullopt;
    double f = 0.0;
    for (const int a : out.corner_actions)
      if (size_t(a) < r.freq.size()) f += r.freq[size_t(a)];
    return f;
  };
  const std::optional<double> whole_freq = chosen_freq(whole);
  const std::optional<double> whole_mean = mean_of(whole, o.mode, page.available, ca, cb);

  g.bands.reserve(page.rows.size() * std::max<size_t>(1, groups.size()));
  for (const auto& r : page.rows) {
    if (r.order >= uint64_t(kNumCards) || r.hands == 0 || !(r.reach > 0)) continue;
    const int card = int(r.order);
    if ((dead >> card) & 1u) continue;
    const int k = key_card_cell(card);
    GridCell& c = g.cells[size_t(k)];
    g.cell_keys[size_t(k)] = r.key.empty() ? key_card_row_key(card) : r.key;
    g.cell_tips[size_t(k)] = key_card_tip(card) + " (" + NumberFormat::thousands(int64_t(r.hands)) + " " +
                             hand_noun(true, r.hands != 1) + ")";
    populate_group_grid_cell(c, g.bands, k, r, groups, o, g.actor_shown, value_mode, out.scale, page.available,
                             total_reach, max_reach, pot, ca, cb, node.values_estimated, true);
    // The corner: the change against the whole range.
    const bool strategy_corner = !value_mode && o.mode != ViewMode::kStrategyEv;
    if (strategy_corner) {
      if (!g.actor_shown) continue;  // a seat that does not act keeps its share of the range
      const auto f = chosen_freq(r);
      c.corner = f && whole_freq ? signed_points_text(*f - *whole_freq) : "";
      continue;
    }
    const auto m = mean_of(r, o.mode, page.available, ca, cb);
    if (!m || !whole_mean) {
      if (o.mode == ViewMode::kStrategyEv && !g.actor_shown) continue;
      c.corner = value_mode ? "–" : "";
      continue;
    }
    const double d = *m - *whole_mean;
    const ViewMode unit = o.mode == ViewMode::kStrategyEv ? ViewMode::kEv : o.mode;
    if (unit == ViewMode::kEv || unit == ViewMode::kCompareEv)
      c.corner = (node.values_estimated && unit == ViewMode::kEv ? "~" : "") + signed_ev_text(o.format, d, pot);
    else
      c.corner = signed_points_text(d);
  }

  g.actions = action_chips(node, o);
  g.title = group_grid_seat_name(node, seat) + (g.actor_shown ? " to act" : "") + "   Key cards   " +
            NumberFormat::thousands(int64_t(whole.hands)) + " " + hand_noun(true, whole.hands != 1);
  return out;
}

// ---- KeyCardsModel ---------------------------------------------------------------------------------------------

void KeyCardsModel::clear() {
  page_.reset();
  built_ = {};
}

void KeyCardsModel::set_page(const NodeView& node, HandTablePage page, const GridOptions& options, int seat,
                             const ActionFilter& action_filter) {
  page_ = std::move(page);
  built_ = build_key_cards_grid(node, *page_, options, seat, action_filter);
}

void KeyCardsModel::rederive(const NodeView& node, const GridOptions& options, int seat,
                             const ActionFilter& action_filter) {
  if (page_) built_ = build_key_cards_grid(node, *page_, options, seat, action_filter);
}

const HandTableRow* KeyCardsModel::row_for_cell(int cell) const {
  if (!page_) return nullptr;
  const int card = key_card_of_cell(cell);
  if (card < 0) return nullptr;
  for (const auto& r : page_->rows)
    if (r.order == uint64_t(card) && r.hands > 0) return &r;
  return nullptr;
}

std::string KeyCardsModel::row_tsv(int cell, const NodeView& node, const GridOptions& options) const {
  const HandTableRow* r = row_for_cell(cell);
  if (!r) return "";
  const auto cols = plo_action_columns(node, options);
  std::string out = "Card\t%Range\tHands";
  for (const auto& c : cols) out += "\t" + c.label;
  out += "\tEV\tEquity\n";
  HandTableVisibleRow vr;
  vr.loaded = true;
  vr.row = r;
  const double total = page_->totals.reach > 0 ? page_->totals.reach : 0.0;
  const auto d = format_plo_table_row(vr, node, options, {}, built_.scale, total, false, node.values_estimated,
                                      page_->available);
  out += card_name(key_card_of_cell(cell)) + "\t" + d.range_pct + "\t" + d.hands_text;
  for (size_t k = 0; k < cols.size(); ++k) out += "\t" + (k < d.action_freqs.size() ? d.action_freqs[k] : "");
  out += "\t" + d.ev_text + "\t" + d.eq_text + "\n";
  return out;
}

}  // namespace gs::app
