#include "component_adapters.hpp"

#include <algorithm>
#include <cmath>

namespace isolver::pk {

using gs::app::NumberFormat;

slint::Color color(const gs::app::Rgb& c, float alpha) {
  const uint32_t a = uint32_t(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
  return slint::Color::from_argb_encoded((c.argb() & 0x00FFFFFFu) | (a << 24));
}

slint::SharedString str(const std::string& s) { return slint::SharedString(std::string_view(s)); }

namespace {
template <class T>
Vec<T> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}
std::vector<slint::SharedString> strings(const std::vector<std::string>& v) {
  std::vector<slint::SharedString> out;
  out.reserve(v.size());
  for (const auto& s : v) out.push_back(str(s));
  return out;
}
GridBandData band(const gs::app::GridBand& b, float alpha = 1.0f) {
  GridBandData d{};
  d.cell = b.cell;
  d.x0 = b.x0;
  d.x1 = b.x1;
  d.color = color(b.color, alpha);
  d.y0 = b.y0;
  d.y1 = b.y1;
  return d;
}
}  // namespace

// ---- StrategyGrid -------------------------------------------------------------------------------------------

StrategyGridFeed::StrategyGridFeed()
    : cells(vec<GridCellData>()), bands(vec<GridBandData>()), descriptions(vec<slint::SharedString>()),
      selected(vec<int>()), row_labels(vec<slint::SharedString>()), col_labels(vec<slint::SharedString>()) {}

size_t StrategyGridFeed::apply(const gs::app::GridModel& g, const gs::app::FilterView& f) {
  std::vector<GridCellData> cv;
  cv.reserve(g.cells.size());
  for (size_t k = 0; k < g.cells.size(); ++k) {
    const auto& c = g.cells[k];
    const bool dim = k < f.cell_dimmed.size() && f.cell_dimmed[k];
    const float a = dim ? gs::app::kFilteredAlpha : 1.0f;
    GridCellData d{};
    d.label = str(c.label);
    d.state = int(c.state);
    d.fill = c.fill;
    d.background = color(c.background, a);
    d.text_color = color(c.text_color, dim ? 0.45f : 1.0f);
    d.corner = str(c.corner);
    d.numbers = str(c.numbers);
    d.light_backdrop = c.light_backdrop;
    d.custom_fill = true;
    d.fill_x = c.fill_x;
    d.fill_y = c.fill_y;
    d.fill_w = c.fill_w;
    d.fill_alpha = c.fill_alpha;
    cv.push_back(d);
  }
  std::vector<GridBandData> bv;
  bv.reserve(g.bands.size());
  for (size_t i = 0; i < g.bands.size(); ++i)
    bv.push_back(band(g.bands[i], i < f.band_dimmed.size() && f.band_dimmed[i] ? gs::app::kFilteredAlpha : 1.0f));
  size_t n = sync(*cells, cv);
  n += sync(*bands, bv);
  sync(*descriptions, strings(gs::app::cell_descriptions(g)));
  sync(*row_labels, strings(g.row_labels));
  sync(*col_labels, strings(g.col_labels));
  return n;
}

void StrategyGridFeed::set_selection(const std::vector<int>& classes) { sync(*selected, classes); }

// ---- ActionSummary ------------------------------------------------------------------------------------------

ActionSummaryFeed::ActionSummaryFeed()
    : actions(vec<ActionChipData>()), mix(vec<GridBandData>()), selected(vec<int>()), chip_states(vec<int>()),
      descriptions(vec<slint::SharedString>()) {}

void ActionSummaryFeed::apply(const gs::app::GridModel& g, const gs::app::FilterView& f,
                              const gs::app::ActionFilter& filter, std::string_view hand_noun) {
  std::vector<ActionChipData> av;
  std::vector<GridBandData> mv;
  std::vector<int> states;
  std::vector<slint::SharedString> desc;
  const std::string noun(hand_noun);
  float x = 0;
  for (size_t i = 0; i < g.actions.size(); ++i) {
    const auto& a = g.actions[i];
    const double shown_freq = a.show_real && a.freq_real ? *a.freq_real : a.freq;
    const std::string freq =
        a.show_real && a.freq_real ? NumberFormat::percent(*a.freq_real) + " real" : NumberFormat::percent(a.freq);
    const std::string combos = NumberFormat::fixed(a.combos, 1) + " " + noun;
    const std::string ev = a.ev ? "EV " + NumberFormat::fixed(*a.ev, 2) : "";
    ActionChipData d{};
    d.action = a.action;
    d.label = str(a.label);
    d.color = color(a.color);
    d.text_color = color(a.color.legible_text());
    d.freq = float(shown_freq);
    d.freq_text = str(freq);
    d.combos_text = str(combos);
    d.ev_text = str(ev);
    d.hover_text = str(gs::app::action_hover_text(a, hand_noun));
    av.push_back(d);
    const int st = i < f.chip_state.size() ? f.chip_state[i] : 0;
    states.push_back(st);
    desc.push_back(str(a.label + ", " + freq + ", " + NumberFormat::fixed(a.combos, 1) + " " + noun +
                       (a.ev ? ", " + ev : "") + (st == 1 ? ", filtered to" : "")));
    if (shown_freq > 0) {
      GridBandData b{};
      b.cell = 0;
      b.x0 = x;
      b.x1 = std::min(1.0f, x + float(shown_freq));
      b.color = color(a.color, st == 2 ? gs::app::kFilteredAlpha : 1.0f);
      mv.push_back(b);
    }
    x += float(shown_freq);
  }
  sync(*actions, av);
  sync(*mix, mv);
  sync(*selected, filter);
  sync(*chip_states, states);
  sync(*descriptions, desc);
}

// ---- HeatLegend ---------------------------------------------------------------------------------------------

HeatLegendFeed::HeatLegendFeed() : stops(vec<slint::Color>()) {}

void HeatLegendFeed::apply(const gs::app::HeatLegend& l) {
  std::vector<slint::Color> s;
  for (const auto& c : l.stops) s.push_back(color(c));
  sync(*stops, s);
  low = l.low;
  mid = l.mid;
  high = l.high;
  description = l.description;
}

// ---- RangeGrid ----------------------------------------------------------------------------------------------

RangeGridFeed::RangeGridFeed()
    : weights(vec<float>()), labels(vec<slint::SharedString>()), texts(vec<slint::SharedString>()),
      descriptions(vec<slint::SharedString>()), blocked(vec<bool>()) {}

void RangeGridFeed::apply(std::span<const float> w, gs::app::CardMask board) {
  const auto cells = gs::app::range_cells(w, board);
  std::vector<float> wv;
  std::vector<slint::SharedString> lv, tv, dv;
  std::vector<bool> bv;
  for (const auto& c : cells) {
    wv.push_back(c.weight);
    lv.push_back(str(c.label));
    tv.push_back(str(c.weight_text));
    dv.push_back(str(c.description));
    bv.push_back(c.blocked);
  }
  sync(*weights, wv);
  sync(*labels, lv);
  sync(*texts, tv);
  sync(*descriptions, dv);
  sync(*blocked, bv);
  caption = gs::app::range_caption(w, board);
}

slint::Color fill_text_color(const gs::app::Rgb& fill) { return color(fill.legible_text()); }

RangeEditor::RangeEditor(gs::app::CardMask board, std::vector<float> weights)
    : board_(board), weights_(std::move(weights)) {
  weights_.resize(size_t(gs::app::kNumCombos), 0.0f);
  refresh();
}

void RangeEditor::refresh() { feed.apply(weights_, board_); }

void RangeEditor::set_weights(std::vector<float> w) {
  weights_ = std::move(w);
  weights_.resize(size_t(gs::app::kNumCombos), 0.0f);
  refresh();
}

void RangeEditor::stroke_started(int cls, bool erase, bool rect) {
  if (stroke_.press(weights_, cls, brush_, erase, rect, board_)) refresh();
}

void RangeEditor::stroke_moved(int cls) {
  if (stroke_.drag(weights_, cls, board_)) refresh();
}

void RangeEditor::stroke_finished() {
  if (auto u = stroke_.end(weights_); u && on_undo) on_undo(*u);
}

void RangeEditor::key_painted(int cls, bool erase) {
  // One press-release on the focus cell: the same click semantics as the pointer (toggle at the brush).
  stroke_.press(weights_, cls, brush_, erase, false, board_);
  refresh();
  stroke_finished();
}

void RangeEditor::brush_preset(int index) {
  if (auto w = gs::app::brush_preset(index)) set_brush(*w);
}

void RangeEditor::set_brush(float w) {
  brush_ = gs::app::clamp_weight(w);
  if (on_brush_changed) on_brush_changed();
}

std::string RangeEditor::brush_text() const { return NumberFormat::percent(brush_, 0); }

// ---- Cards --------------------------------------------------------------------------------------------------

namespace {
std::vector<slint::Color> suit_colors(bool four_color, const gs::app::Rgb& ink) {
  std::vector<slint::Color> v;
  for (int s = 0; s < 4; ++s) v.push_back(color(gs::app::suit_color(s, four_color, ink)));
  return v;
}
}  // namespace

CardPickerFeed::CardPickerFeed()
    : cards(vec<CardData>()), descriptions(vec<slint::SharedString>()), suit_colors(vec<slint::Color>()) {}

void CardPickerFeed::apply(const std::vector<gs::app::PickerCard>& pc, bool four_color) {
  std::vector<CardData> cv;
  std::vector<slint::SharedString> dv;
  for (const auto& p : pc) {
    CardData d{};
    d.card = p.card;
    d.label = str(p.label);
    d.state = int(p.state);
    d.representative = str(p.representative >= 0 && p.representative != p.card ? gs::app::card_face(p.representative) : "");
    cv.push_back(d);
    dv.push_back(str(p.description));
  }
  sync(*cards, cv);
  sync(*descriptions, dv);
  sync(*suit_colors, isolver::pk::suit_colors(four_color, gs::app::Rgb{0.07, 0.07, 0.07}));
}

BoardFeed::BoardFeed() : slots(vec<CardData>()), descriptions(vec<slint::SharedString>()), suit_colors(vec<slint::Color>()) {}

void BoardFeed::apply(std::span<const int32_t> board, int slot_count, bool four_color) {
  std::vector<CardData> sv;
  std::vector<slint::SharedString> dv;
  for (const auto& s : gs::app::board_slots(board, slot_count)) {
    CardData d{};
    d.card = s.card;
    d.label = str(s.label);
    sv.push_back(d);
    dv.push_back(str(s.description));
  }
  sync(*slots, sv);
  sync(*descriptions, dv);
  sync(*suit_colors, isolver::pk::suit_colors(four_color, gs::app::Rgb{0.07, 0.07, 0.07}));
  description = gs::app::board_description(board);
}

// ---- ComboDetail --------------------------------------------------------------------------------------------

ComboDetailFeed::ComboDetailFeed()
    : rows(vec<ComboRowData>()), columns(vec<slint::SharedString>()), statuses(vec<slint::SharedString>()),
      descriptions(vec<slint::SharedString>()), matrix_rows(vec<slint::SharedString>()),
      matrix_columns(vec<slint::SharedString>()), matrix(vec<int>()) {}

namespace {
ComboRowData row_data(const gs::app::ComboTable::Row& r) {
  ComboRowData d{};
  d.combo = str(r.name);
  d.state = r.state;
  auto b = vec<GridBandData>();
  for (const auto& x : r.bands) b->push_back(band(x));
  auto v = vec<slint::SharedString>();
  for (const auto& s : r.values) v->push_back(str(s));
  d.bands = b;
  d.values = v;
  return d;
}
}  // namespace

bool ComboDetailFeed::apply(const gs::app::ComboTable& t, gs::app::ComboSort sort, bool desc) {
  const int sc = gs::app::column_for_sort(t, sort);
  if (initialized && t.rows.empty() && rows->row_count() == 0 && t.columns.empty() && columns->row_count() == 0 &&
      t.title == title && t.caption == caption && t.empty_text == empty_text && sc == sort_column &&
      desc == descending) {
    return false;
  }
  initialized = true;
  std::vector<ComboRowData> rv;
  std::vector<slint::SharedString> sv, dv;
  for (const auto& r : t.rows) {
    rv.push_back(row_data(r));
    sv.push_back(str(r.status));
    dv.push_back(str(r.description));
  }
  if (!rv.empty() || rows->row_count() > 0) rows->set_vector(rv);  // nested models: replace only when non-empty
  sync(*statuses, sv);
  sync(*descriptions, dv);
  sync(*columns, strings(t.columns));
  std::vector<int> m;
  if (!t.rows.empty()) m.assign(t.matrix.begin(), t.matrix.end());
  sync(*matrix, m);
  sync(*matrix_rows, strings(std::vector<std::string>(t.matrix_rows.begin(), t.matrix_rows.end())));
  sync(*matrix_columns, strings(std::vector<std::string>(t.matrix_columns.begin(), t.matrix_columns.end())));
  class_row = row_data(t.class_row);
  title = t.title;
  caption = t.caption;
  empty_text = t.empty_text;
  descending = desc;
  sort_column = sc;
  return true;
}

// ---- LineView -----------------------------------------------------------------------------------------------

namespace {
bool same_line_boxes(const std::vector<gs::app::LineBox>& a, const std::vector<gs::app::LineBox>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].kind != b[i].kind || a[i].title != b[i].title || a[i].card_index != b[i].card_index ||
        a[i].card != b[i].card || a[i].isomorphic() != b[i].isomorphic() || a[i].description != b[i].description ||
        a[i].current != b[i].current || a[i].line_freq_text != b[i].line_freq_text || a[i].locked != b[i].locked ||
        a[i].subtree_locked != b[i].subtree_locked || a[i].items.size() != b[i].items.size())
      return false;
    for (size_t j = 0; j < a[i].items.size(); ++j) {
      const auto& x = a[i].items[j];
      const auto& y = b[i].items[j];
      if (x.action != y.action || x.label != y.label || x.freq_text != y.freq_text ||
          x.color.argb() != y.color.argb() || x.taken != y.taken)
        return false;
    }
  }
  return true;
}
}  // namespace

LineFeed::LineFeed() : boxes(vec<LineBoxData>()) {}

void LineFeed::apply(const std::vector<gs::app::LineBox>& bx, bool four_color) {
  if (initialized && four_color == last_four_color && same_line_boxes(bx, last_input)) return;
  initialized = true;
  last_four_color = four_color;
  last_input = bx;
  using Kind = gs::app::LineBox::Kind;
  std::vector<LineBoxData> v;
  widest_label.clear();
  for (const auto& b : bx) {
    LineBoxData d{};
    d.kind = b.kind == Kind::kDecision ? 0 : b.kind == Kind::kChance ? 1 : 2;  // 2: fold / showdown
    d.title = str(b.title);
    auto entries = vec<LineEntryData>();
    for (const auto& e : b.items) {
      LineEntryData x{};
      x.action = e.action;
      x.label = str(e.label);
      x.freq_text = str(e.freq_text);
      x.color = color(e.color);
      x.taken = e.taken;
      if (e.label.size() > widest_label.size()) widest_label = e.label;
      entries->push_back(x);
    }
    d.entries = entries;
    d.card = str(b.card_index >= 0 ? gs::app::card_face(b.card_index) : b.card);
    d.card_color = b.card_index >= 0 ? color(gs::app::suit_color(gs::app::card_suit(b.card_index), four_color))
                                     : color(gs::app::Rgb{0.07, 0.07, 0.07});
    d.isomorphic = b.isomorphic();
    d.description = str(b.description);
    d.current = b.current;
    d.line_freq_text = str(b.line_freq_text);
    d.locked = b.locked;
    d.subtree_locked = b.subtree_locked;
    v.push_back(d);
  }
  boxes->set_vector(v);
}

}  // namespace isolver::pk
