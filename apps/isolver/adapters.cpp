#include "adapters.hpp"

#include <algorithm>

#include "app/format.hpp"
#include "app/hand_math.hpp"

namespace isolver {

using gs::app::NumberFormat;

slint::Color to_slint(const gs::app::Rgb& c) { return slint::Color::from_argb_encoded(c.argb()); }
slint::SharedString to_ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

namespace {
using Row = std::shared_ptr<slint::Model<slint::StandardListViewItem>>;
using Rows = std::shared_ptr<slint::Model<Row>>;

Row make_row(std::initializer_list<std::string> cols) {
  auto r = std::make_shared<slint::VectorModel<slint::StandardListViewItem>>();
  for (const auto& c : cols) r->push_back(slint::StandardListViewItem{to_ss(c)});
  return r;
}

template <class T>
size_t sync(slint::VectorModel<T>& m, const std::vector<T>& v) {
  // Same length: update changed rows in place; otherwise replace the contents (one reset notification).
  if (m.row_count() != v.size()) {
    m.set_vector(v);
    return v.size();
  }
  size_t n = 0;
  for (size_t i = 0; i < v.size(); ++i)
    if (!(m.row_data(i) == v[i])) m.set_row_data(i, v[i]), ++n;
  return n;
}
}  // namespace

GridAdapter::GridAdapter()
    : cells(std::make_shared<slint::VectorModel<GridCellData>>()),
      bands(std::make_shared<slint::VectorModel<GridBandData>>()),
      actions(std::make_shared<slint::VectorModel<ActionChipData>>()),
      mix(std::make_shared<slint::VectorModel<GridBandData>>()) {}

size_t GridAdapter::apply(const gs::app::GridModel& g) {
  std::vector<GridCellData> cv;
  cv.reserve(g.cells.size());
  for (const auto& c : g.cells) {
    GridCellData d{};
    d.label = to_ss(c.label);
    d.state = int(c.state);
    d.fill = c.fill;
    d.background = to_slint(c.background);
    d.text_color = to_slint(c.text_color);
    d.corner = to_ss(c.corner);
    d.numbers = to_ss(c.numbers);
    d.light_backdrop = c.light_backdrop;
    d.custom_fill = true;
    d.fill_x = c.fill_x;
    d.fill_y = c.fill_y;
    d.fill_w = c.fill_w;
    d.fill_alpha = c.fill_alpha;
    cv.push_back(d);
  }
  band_buf_.clear();
  for (const auto& b : g.bands) {
    GridBandData bd{};
    bd.cell = b.cell;
    bd.x0 = b.x0;
    bd.x1 = b.x1;
    bd.color = to_slint(b.color);
    bd.y0 = b.y0;
    bd.y1 = b.y1;
    band_buf_.push_back(bd);
  }
  std::vector<ActionChipData> av;
  std::vector<GridBandData> mv;
  float x = 0;
  for (const auto& a : g.actions) {
    std::string ev = a.ev ? "EV " + NumberFormat::fixed(*a.ev, 2) : "";
    av.push_back({a.action, to_ss(a.label), to_slint(a.color), to_slint(a.color.legible_text()),
                  float(a.freq), to_ss(NumberFormat::percent(a.freq)),
                  to_ss(NumberFormat::fixed(a.combos, 1) + "c"), to_ss(ev),
                  to_ss(gs::app::action_hover_text(a))});
    if (a.freq > 0) {
      GridBandData mb{};
      mb.cell = 0;
      mb.x0 = x;
      mb.x1 = std::min(1.0f, x + float(a.freq));
      mb.color = to_slint(a.color);
      mv.push_back(mb);
    }
    x += float(a.freq);
  }
  size_t n = sync(*cells, cv);
  n += sync(*bands, band_buf_);
  sync(*actions, av);
  sync(*mix, mv);
  return n;
}

MenuModels make_menu_models() {
  using gs::app::MenuId;
  std::vector<std::vector<std::vector<MenuEntry>>> menus(9);
  const auto platform = gs::app::current_platform();
  for (const auto& c : gs::app::commands()) {
    if (c.role != gs::app::MenuRole::kNone) continue;  // About / Settings / Quit: static items with roles
    auto& sections = menus[size_t(c.menu)];
    if (sections.size() <= size_t(c.group)) sections.resize(size_t(c.group) + 1);
    // Value-initialise: slint::Keys() = default leaves the modifier flags of its inner struct
    // indeterminate under default-initialisation, and a garbage Keys makes muda reject the item on macOS
    // (Slint then inserts the following items at wrong indices: NSMenu throws). gui_s0.md §4.
    MenuEntry e{};
    e.id = to_ss(std::string(c.id));
    e.enabled = true;
    std::string title(c.title);
    if (c.bare_key) {
      title += "    " + gs::app::shortcut_text(c.shortcut, platform);  // shown, not bound (U1-4)
    } else if (!c.shortcut.empty()) {
      if (auto k = slint::Keys::from_parts(gs::app::shortcut_parts(c.shortcut))) e.shortcut = *k;
    }
    e.title = to_ss(title);
    sections[size_t(c.group)].push_back(e);
  }
  auto make = [&](MenuId id) {
    auto m = std::make_shared<slint::VectorModel<MenuModels::Section>>();
    auto& sections = menus[size_t(id)];
    sections.resize(std::max<size_t>(sections.size(), 4));  // the .slint indexes sections 0..3
    for (auto& s : sections) m->push_back(std::make_shared<slint::VectorModel<MenuEntry>>(s));
    return m;
  };
  return {make(MenuId::kFile), make(MenuId::kEdit),   make(MenuId::kView), make(MenuId::kNavigate),
          make(MenuId::kTree), make(MenuId::kSolver), make(MenuId::kHelp)};
}

Rows shortcut_rows(const std::string& filter, int sort_column, bool ascending) {
  struct R {
    std::string menu, title, keys;
  };
  std::vector<R> rows;
  const auto platform = gs::app::current_platform();
  auto lower = [](std::string s) {
    for (auto& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
  };
  const std::string f = lower(filter);
  for (const auto& c : gs::app::commands()) {
    R r{std::string(gs::app::menu_title(c.menu)), std::string(c.title),
        gs::app::shortcut_text(c.shortcut, platform)};
    if (!f.empty() && lower(r.menu + " " + r.title + " " + r.keys).find(f) == std::string::npos) continue;
    rows.push_back(std::move(r));
  }
  if (sort_column >= 0 && sort_column <= 2) {
    auto key = [&](const R& r) -> const std::string& {
      return sort_column == 0 ? r.menu : sort_column == 1 ? r.title : r.keys;
    };
    std::stable_sort(rows.begin(), rows.end(),
                     [&](const R& a, const R& b) { return ascending ? key(a) < key(b) : key(b) < key(a); });
  }
  auto out = std::make_shared<slint::VectorModel<Row>>();
  for (const auto& r : rows) out->push_back(make_row({r.menu, r.title, r.keys}));
  return out;
}

Rows action_rows(const gs::app::GridModel& g) {
  auto out = std::make_shared<slint::VectorModel<Row>>();
  for (const auto& a : g.actions)
    out->push_back(make_row({a.label, NumberFormat::percent(a.freq), NumberFormat::fixed(a.combos, 1),
                             a.ev ? NumberFormat::fixed(*a.ev, 2) : "-"}));
  return out;
}

void combo_detail(const gs::api::NodeView& node, const gs::app::GridModel& g,
                  const gs::app::ActionPalette& palette, int cls, std::string& title,
                  std::shared_ptr<slint::Model<ComboRowData>>& rows,
                  std::shared_ptr<slint::Model<slint::SharedString>>& columns) {
  auto rv = std::make_shared<slint::VectorModel<ComboRowData>>();
  auto cv = std::make_shared<slint::VectorModel<slint::SharedString>>();
  rows = rv;
  columns = cv;
  if (cls < 0 || g.cells.empty()) {
    title = "Hover a cell";
    return;
  }
  const gs::app::ClassDetail d = gs::app::class_detail(node, g.seat, cls);
  const auto& actions = node.header.actions;
  const auto colors = palette.colors(actions);
  std::vector<int> order;
  for (const auto& chip : g.actions) order.push_back(chip.action);
  title = gs::app::class_table()[cls].name + "   " + NumberFormat::fixed(d.aggregate.combos, 2) + " combos";
  for (const int a : order) cv->push_back(to_ss(actions[size_t(a)].label));
  cv->push_back("EV");
  for (const auto& r : d.rows) {
    ComboRowData row;
    row.combo = to_ss(gs::app::combo_name(r.combo));
    row.state = r.state == gs::app::ComboRow::State::kPresent      ? 0
                : r.state == gs::app::ComboRow::State::kNotInRange ? 1
                                                                   : 2;
    auto bands = std::make_shared<slint::VectorModel<GridBandData>>();
    auto values = std::make_shared<slint::VectorModel<slint::SharedString>>();
    float x = 0;
    for (const int a : order) {
      const double p = size_t(a) < r.strategy.size() ? r.strategy[size_t(a)] : 0;
      if (p > 0.002) {
        GridBandData gb{};
        gb.cell = 0;
        gb.x0 = x;
        gb.x1 = std::min(1.0f, x + float(p));
        gb.color = to_slint(colors[size_t(a)]);
        bands->push_back(gb);
      }
      x += float(p);
      values->push_back(to_ss(r.strategy.empty() ? "-" : NumberFormat::percent(p, 0)));
    }
    values->push_back(to_ss(r.ev ? NumberFormat::fixed(*r.ev, 2) : "-"));
    row.bands = bands;
    row.values = values;
    rv->push_back(row);
  }
}

}  // namespace isolver
