#include "app/range_sheet.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/features.hpp"
#include "app/pk_combo.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {
bool blank(const std::string& s) {
  for (char c : s)
    if (!std::isspace(static_cast<unsigned char>(c))) return false;
  return true;
}
}  // namespace

RangeSheet::RangeSheet(int seat, std::string title, const std::string& text, CardMask board)
    : seat_(seat), title_(std::move(title)), board_(board), weights_(size_t(kNumCombos), 0.0f) {
  const gs::api::RangeParse r = gs::api::parse_range(text);
  if (r.status.ok() && r.weights.size() == size_t(kNumCombos)) weights_ = r.weights;
  opened_ = weights_;
  text_ = text;
  text_check_ = r.status.ok() || blank(text) ? FieldCheck{} : FieldCheck{FieldState::kError, r.status.message, {}, {}};
  if (!text_check_.ok()) std::tie(text_check_.error_pos, text_check_.error_len) = range_error_span(text, r.status.message);
}

void RangeSheet::refresh_text() {
  text_ = gs::api::format_range(weights_);
  text_check_ = {};
  ++text_rev_;
}

void RangeSheet::replace(std::vector<float> w, const std::string& label) {
  end_text();
  if (w == weights_) return;
  auto before = weights_;
  weights_ = std::move(w);
  auto after = weights_;
  undo_.push(label, [this, before] { weights_ = before; refresh_text(); }, [this, after] { weights_ = after; refresh_text(); });
  refresh_text();
}

bool RangeSheet::press(int cls, bool erase, bool rect) {
  end_text();
  return stroke_.press(weights_, cls, brush_, erase, rect, board_);
}

bool RangeSheet::drag(int cls) { return stroke_.drag(weights_, cls, board_); }

bool RangeSheet::release() {
  const auto u = stroke_.end(weights_);
  if (!u) return false;
  undo_.push("Paint", [this, b = u->before] { weights_ = b; refresh_text(); },
             [this, a = u->after] { weights_ = a; refresh_text(); });
  refresh_text();
  return true;
}

bool RangeSheet::key_paint(int cls, bool erase) {
  end_text();
  stroke_.press(weights_, cls, brush_, erase, false, board_);
  return release();
}

void RangeSheet::set_brush(float w) { brush_ = clamp_weight(w); }

bool RangeSheet::brush_preset(int index) {
  const auto w = gs::app::brush_preset(index);
  if (!w) return false;
  brush_ = *w;
  return true;
}

void RangeSheet::step_brush(int direction) {
  const float w = brush_ + 0.05f * float(direction > 0 ? 1 : direction < 0 ? -1 : 0);
  brush_ = clamp_weight(std::round(w * 100.0f) / 100.0f);
}

bool RangeSheet::set_brush_text(const std::string& text) {
  std::string t = text;
  while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
  bool percent = !t.empty() && t.back() == '%';
  if (percent) t.pop_back();
  const char* begin = t.c_str();
  while (*begin && std::isspace(static_cast<unsigned char>(*begin))) ++begin;
  char* end = nullptr;
  const float v = std::strtof(begin, &end);
  while (end && *end && std::isspace(static_cast<unsigned char>(*end))) ++end;
  if (end == begin || !end || *end != '\0' || !std::isfinite(v)) return false;
  if (v > 1.0f) percent = true;  // "50" = 50 %
  set_brush(std::round((percent ? v / 100.0f : v) * 100.0f) / 100.0f);
  return true;
}

std::string RangeSheet::brush_field_text() const {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%.2f", double(brush_));
  std::string s = buf;
  while (s.back() == '0') s.pop_back();
  if (s.back() == '.') s.pop_back();
  return s;
}

std::vector<RangeSheet::Menu> RangeSheet::menus() const {
  std::vector<Menu> out = {
      {"File", {{"Save Current Range…", "sheet.save"}, {"Show Ranges Folder", "sheet.ranges_folder"}}},
      {"Copy / Paste", {{"Copy Range", "sheet.copy"}, {"Paste Range", "sheet.paste"}}},
  };
  if (feature_available(Feature::kRangeHandOrders))
    out.push_back({"Preflop orders",
                   {{"Save Current Preflop Order", "sheet.order.save"},
                    {"Copy Current Preflop Order", "sheet.order.copy"},
                    {"Paste Preflop Order", "sheet.order.paste"},
                    {"Reset to Default", "sheet.order.reset"}}});
  out.push_back({"Selection",
                 {{"Select All", "sheet.all"},
                  {"Select None", "sheet.clear"},
                  {"Invert", "sheet.invert"},
                  {"Undo", "sheet.undo", can_undo()},
                  {"Redo", "sheet.redo", can_redo()}}});
  out.push_back({"View", {{"Weights in Cells", "sheet.weights", true, show_weights_}}});
  if (feature_available(Feature::kRangeArithmetic))
    out.push_back({"Range Arithmetic",
                   {{"Add the Clipboard Range (+)", "sheet.arith.add"},
                    {"Subtract the Clipboard Range (−)", "sheet.arith.sub"},
                    {"Maximum of Both", "sheet.arith.max"},
                    {"Minimum of Both", "sheet.arith.min"}}});
  return out;
}

FieldCheck RangeSheet::set_text(const std::string& text) {
  text_ = text;
  if (blank(text)) {  // an empty box is the empty range
    text_check_ = {};
    text_check_.state = FieldState::kEmpty;
    if (!text_before_) text_before_ = weights_;
    weights_.assign(size_t(kNumCombos), 0.0f);
    return text_check_;
  }
  const gs::api::RangeParse r = gs::api::parse_range(text);
  if (!r.status.ok()) {
    text_check_ = {};
    text_check_.state = FieldState::kError;
    text_check_.message = r.status.message;
    std::tie(text_check_.error_pos, text_check_.error_len) = range_error_span(text, r.status.message);
    return text_check_;
  }
  text_check_ = {};
  if (!text_before_) text_before_ = weights_;
  weights_ = r.weights;
  return text_check_;
}

void RangeSheet::end_text() {
  if (!text_before_) return;
  auto before = std::move(*text_before_);
  text_before_.reset();
  if (before == weights_) return;
  auto after = weights_;
  undo_.push("Typing", [this, before] { weights_ = before; refresh_text(); },
             [this, after] { weights_ = after; refresh_text(); });
}

bool RangeSheet::invert() {
  std::vector<float> w = weights_;
  for (auto& x : w) x = 1.0f - clamp_weight(x);
  replace(std::move(w), "Invert");
  return true;
}

bool RangeSheet::clear() {
  replace(std::vector<float>(size_t(kNumCombos), 0.0f), "Clear");
  return true;
}

bool RangeSheet::select_all() {
  replace(std::vector<float>(size_t(kNumCombos), 1.0f), "Select All");
  return true;
}

FieldCheck RangeSheet::replace_text(const std::string& text, const std::string& label) {
  end_text();
  const gs::api::RangeParse r = gs::api::parse_range(text);
  if (!r.status.ok() || r.weights.size() != size_t(kNumCombos)) {
    FieldCheck c;
    c.state = FieldState::kError;
    c.message = r.status.ok() ? std::string("not a range") : r.status.message;
    return c;
  }
  if (r.weights == weights_)
    refresh_text();  // nothing to undo; the box still shows the range formatted
  else
    replace(r.weights, label);
  return {};
}

std::vector<RangeSheet::ComboTile> RangeSheet::combo_tiles(int cls) const {
  std::vector<ComboTile> v;
  if (cls < 0 || cls >= kNumClasses) return v;
  const HandClassInfo& info = class_table()[size_t(cls)];
  for (int i = 0; i < info.count; ++i) {
    ComboTile t;
    t.combo = info.combos[size_t(i)];
    const ComboCards c = combo_table()[size_t(t.combo)];
    t.cards = {int(c.hi), int(c.lo)};  // high card first, as combo_name ("AsKs", "QhQd")
    t.weight = size_t(t.combo) < weights_.size() ? weights_[size_t(t.combo)] : 0.0f;
    t.blocked = (combo_mask(t.combo) & board_) != 0;
    v.push_back(t);
  }
  std::stable_sort(v.begin(), v.end(), [](const ComboTile& a, const ComboTile& b) {
    return tile_slot(a.combo) < tile_slot(b.combo);
  });
  return v;
}

bool RangeSheet::undo() {
  end_text();
  return undo_.undo();
}

bool RangeSheet::redo() {
  end_text();
  return undo_.redo();
}

std::string RangeSheet::caption() const { return range_caption(weights_, board_); }

std::string RangeSheet::result() const { return gs::api::format_range(weights_); }

bool RangeSheet::changed() const { return weights_ != opened_; }

}  // namespace gs::app
