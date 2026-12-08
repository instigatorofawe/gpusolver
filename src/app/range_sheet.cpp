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

std::string format_pct_field(double v) {
  char buf[24];
  const double rounded = std::round(v * 10.0) / 10.0;
  if (std::fabs(rounded - std::round(rounded)) < 1e-6)
    std::snprintf(buf, sizeof buf, "%.0f", std::round(rounded));
  else
    std::snprintf(buf, sizeof buf, "%.1f", rounded);
  return buf;
}

bool preset_matches_class(std::string_view preset_id, int cls) {
  if (cls < 0 || cls >= kNumClasses) return false;
  const int row = cls / kGridSize;
  const int col = cls % kGridSize;
  const int hi = 12 - std::min(row, col);  // 0=2 .. 12=A
  const int lo = 12 - std::max(row, col);
  const bool pair = (row == col);
  const bool suited = (row < col);
  const bool offsuit = (row > col);
  const int gap = hi - lo;
  if (preset_id == "pairs") return pair;
  if (preset_id == "suited") return suited;
  if (preset_id == "offsuit") return offsuit;
  if (preset_id == "broadways") return hi >= 8 && lo >= 8;
  if (preset_id == "suited_broadways") return suited && hi >= 8 && lo >= 8;
  if (preset_id == "offsuit_broadways") return offsuit && hi >= 8 && lo >= 8;
  if (preset_id == "suited_connectors") return suited && gap == 1;
  if (preset_id == "suited_gappers") return suited && gap == 2;
  if (preset_id == "suited_aces") return suited && hi == 12;
  if (preset_id == "all_aces") return hi == 12;
  if (preset_id == "all_kings") return hi == 11 || lo == 11;
  if (preset_id == "no_pairs") return !pair;
  return false;
}

}  // namespace

RangeSheet::RangeSheet(int seat, std::string title, const std::string& text, CardMask board,
                       const std::string& other_text, std::string other_label)
    : seat_(seat),
      title_(std::move(title)),
      board_(board),
      weights_(size_t(kNumCombos), 0.0f),
      other_weights_(size_t(kNumCombos), 0.0f),
      other_label_(std::move(other_label)),
      locked_(size_t(kNumCombos), 0),
      hand_order_(default_hand_order().order),
      hand_order_id_(default_hand_order().id),
      hand_order_title_(default_hand_order().title) {
  const RangeImportResult r = import_range_text(text);
  if (r.ok && r.weights.size() == size_t(kNumCombos)) weights_ = r.weights;
  opened_ = weights_;
  if (!other_text.empty()) {
    const RangeImportResult o = import_range_text(other_text);
    if (o.ok && o.weights.size() == size_t(kNumCombos)) other_weights_ = o.weights;
  }
  other_opened_ = other_weights_;
  text_ = text;
  text_check_ = r.ok || blank(text) ? FieldCheck{} : FieldCheck{FieldState::kError, r.error, {}, {}};
  if (!text_check_.ok()) std::tie(text_check_.error_pos, text_check_.error_len) = range_error_span(text, r.error);
}

void RangeSheet::refresh_text() {
  text_ = gs::api::format_range(weights_);
  text_check_ = {};
  ++text_rev_;
}

void RangeSheet::apply_slider_state(const SliderState& s) {
  top_from_ = s.from;
  top_to_ = s.to;
  slider_applied_ = s.applied;
  from_to_mode_ = s.from_to;
}

void RangeSheet::replace(std::vector<float> w, const std::string& label, std::optional<SliderState> after_slider,
                         std::optional<SliderState> before_slider) {
  end_text();
  end_slider();
  const SliderState before_s = before_slider ? *before_slider : current_slider_state();
  const SliderState after_s = after_slider ? *after_slider : SliderState{top_from_, top_to_, false, from_to_mode_};
  if (w == weights_) {
    apply_slider_state(after_s);
    return;
  }
  auto before = weights_;
  weights_ = std::move(w);
  apply_slider_state(after_s);
  auto after = weights_;
  undo_.push(
      label,
      [this, before, before_s] {
        weights_ = before;
        apply_slider_state(before_s);
        refresh_text();
      },
      [this, after, after_s] {
        weights_ = after;
        apply_slider_state(after_s);
        refresh_text();
      });
  refresh_text();
}

bool RangeSheet::press(int cls, bool erase, bool rect) {
  end_text();
  end_slider();
  stroke_before_state_ = current_slider_state();
  const bool started = stroke_.press(weights_, cls, brush_, erase, rect, board_, &locked_, suit_masks_);
  if (started) slider_applied_ = false;
  return started;
}

bool RangeSheet::drag(int cls) { return stroke_.drag(weights_, cls, board_, &locked_, suit_masks_); }

bool RangeSheet::release() {
  const auto u = stroke_.end(weights_);
  if (!u) {
    slider_applied_ = stroke_before_state_.applied;
    return false;
  }
  const SliderState before_s = stroke_before_state_;
  const SliderState after_s{top_from_, top_to_, false, from_to_mode_};
  apply_slider_state(after_s);
  undo_.push(
      "Paint",
      [this, b = u->before, before_s] {
        weights_ = b;
        apply_slider_state(before_s);
        refresh_text();
      },
      [this, a = u->after, after_s] {
        weights_ = a;
        apply_slider_state(after_s);
        refresh_text();
      });
  refresh_text();
  return true;
}

bool RangeSheet::key_paint(int cls, bool erase) {
  end_text();
  end_slider();
  stroke_before_state_ = current_slider_state();
  if (stroke_.press(weights_, cls, brush_, erase, false, board_, &locked_, suit_masks_)) slider_applied_ = false;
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

// ---- Select presets ---------------------------------------------------------------------------------------

const std::vector<RangeSheet::Preset>& RangeSheet::presets() {
  static const std::vector<Preset> kPresets = {
      {"pairs", "Pocket Pairs (22+)"},
      {"suited", "Suited Hands"},
      {"offsuit", "Offsuit Hands"},
      {"broadways", "Broadways (T+)"},
      {"suited_broadways", "Suited Broadways"},
      {"offsuit_broadways", "Offsuit Broadways"},
      {"suited_connectors", "Suited Connectors"},
      {"suited_gappers", "Suited 1-Gappers"},
      {"suited_aces", "Suited Aces (A2s+)"},
      {"all_aces", "All Aces (Ax)"},
      {"all_kings", "All Kings (Kx)"},
      {"no_pairs", "No Pairs"},
  };
  return kPresets;
}

bool RangeSheet::apply_preset(std::string_view preset_id) {
  const Preset* found = nullptr;
  for (const auto& p : presets())
    if (p.id == preset_id) found = &p;
  if (!found) return false;
  std::vector<float> w = weights_;
  const float target = brush_ > 0.0f ? brush_ : 1.0f;
  const auto& classes = class_table();
  for (int cls = 0; cls < kNumClasses; ++cls) {
    const bool match = preset_matches_class(preset_id, cls);
    const HandClassInfo& info = classes[size_t(cls)];
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (locked_[size_t(c)] != 0) continue;
      if (match && combo_matches_suits(c, suit_masks_)) {
        w[size_t(c)] = preset_add_ ? std::max(w[size_t(c)], target) : target;
      } else if (!preset_add_) {
        w[size_t(c)] = 0.0f;
      }
    }
  }
  replace(std::move(w), (preset_add_ ? "Add Preset: " : "Preset: ") + found->title);
  return true;
}

std::vector<RangeSheet::MenuItem> RangeSheet::preset_menu_items() const {
  std::vector<MenuItem> items;
  items.push_back({"Add to current range", "sheet.preset.add", true, preset_add_});
  for (const auto& p : presets()) {
    items.push_back({p.title, "sheet.preset:" + p.id, true, false});
  }
  return items;
}

// ---- Range arithmetic -------------------------------------------------------------------------------------

FieldCheck RangeSheet::apply_arithmetic(RangeArithOp op, std::string_view clipboard_text) {
  end_text();
  end_slider();
  const std::string_view trimmed = clipboard_text;
  if (blank(std::string(trimmed))) {
    FieldCheck c;
    c.state = FieldState::kError;
    c.message = "the clipboard is empty";
    return c;
  }
  const RangeImportResult r = import_range_text(clipboard_text);
  if (!r.ok || r.weights.size() != size_t(kNumCombos)) {
    FieldCheck c;
    c.state = FieldState::kError;
    c.message = r.error.empty() ? std::string("clipboard text is not a range") : r.error;
    return c;
  }
  replace(combine_ranges(weights_, r.weights, op, &locked_), arith_label(op));
  return {};
}

// ---- Suit toggles -----------------------------------------------------------------------------------------

bool RangeSheet::suit_on(int row, int suit) const {
  if (row < 0 || row >= 2 || suit < 0 || suit >= 4) return false;
  return (suit_masks_[size_t(row)] & (1u << suit)) != 0;
}

void RangeSheet::toggle_suit(int row, int suit, bool solo) {
  if (row < 0 || row >= 2 || suit < 0 || suit >= 4) return;
  const uint8_t bit = uint8_t(1u << suit);
  if (solo) {
    suit_masks_[size_t(row)] = (suit_masks_[size_t(row)] == bit) ? 0x0Fu : bit;
  } else {
    suit_masks_[size_t(row)] ^= bit;
  }
}

void RangeSheet::reset_suits() { suit_masks_ = {0x0Fu, 0x0Fu}; }

// ---- Combo tiles, pin-to-paint, and locks -----------------------------------------------------------------

void RangeSheet::set_pinned_class(int cls) {
  pinned_class_ = (cls >= 0 && cls < kNumClasses) ? cls : -1;
}

void RangeSheet::toggle_pin(int cls) {
  if (cls < 0 || cls >= kNumClasses) {
    pinned_class_ = -1;
    return;
  }
  pinned_class_ = (pinned_class_ == cls) ? -1 : cls;
}

bool RangeSheet::click_combo(int combo, bool erase) {
  if (combo < 0 || combo >= kNumCombos) return false;
  if ((combo_mask(combo) & board_) != 0) return false;
  if (locked_[size_t(combo)] != 0) return false;
  end_text();
  end_slider();
  float target = erase ? 0.0f : clamp_weight(brush_);
  if (!erase && target > 0.0f && std::fabs(weights_[size_t(combo)] - target) < 1e-6f) target = 0.0f;
  if (std::fabs(weights_[size_t(combo)] - target) < 1e-6f) return false;
  std::vector<float> next = weights_;
  next[size_t(combo)] = target;
  replace(std::move(next), "Paint " + combo_name(combo));
  return true;
}

bool RangeSheet::toggle_combo_lock(int combo) {
  if (combo < 0 || combo >= kNumCombos) return false;
  if ((combo_mask(combo) & board_) != 0) return false;
  locked_[size_t(combo)] = locked_[size_t(combo)] ? 0 : 1;
  return true;
}

bool RangeSheet::toggle_class_lock(int cls) {
  if (cls < 0 || cls >= kNumClasses) return false;
  const HandClassInfo& info = class_table()[size_t(cls)];
  const bool unlock = class_all_locked(cls);
  bool changed = false;
  for (int i = 0; i < info.count; ++i) {
    const int c = info.combos[size_t(i)];
    if ((combo_mask(c) & board_) != 0) continue;
    const uint8_t want = unlock ? 0 : 1;
    if (locked_[size_t(c)] != want) {
      locked_[size_t(c)] = want;
      changed = true;
    }
  }
  return changed;
}

void RangeSheet::lock_in_range() {
  for (int c = 0; c < kNumCombos; ++c) {
    if ((combo_mask(c) & board_) != 0) continue;
    if (weights_[size_t(c)] > 0.0f) locked_[size_t(c)] = 1;
  }
}

void RangeSheet::unlock_all() { std::fill(locked_.begin(), locked_.end(), uint8_t(0)); }

int RangeSheet::locked_count() const {
  int n = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (locked_[size_t(c)] != 0 && (combo_mask(c) & board_) == 0) ++n;
  return n;
}

bool RangeSheet::class_has_lock(int cls) const {
  if (cls < 0 || cls >= kNumClasses) return false;
  const HandClassInfo& info = class_table()[size_t(cls)];
  for (int i = 0; i < info.count; ++i) {
    const int c = info.combos[size_t(i)];
    if ((combo_mask(c) & board_) == 0 && locked_[size_t(c)] != 0) return true;
  }
  return false;
}

bool RangeSheet::class_all_locked(int cls) const {
  if (cls < 0 || cls >= kNumClasses) return false;
  const HandClassInfo& info = class_table()[size_t(cls)];
  int live_n = 0;
  for (int i = 0; i < info.count; ++i) {
    const int c = info.combos[size_t(i)];
    if ((combo_mask(c) & board_) != 0) continue;
    ++live_n;
    if (locked_[size_t(c)] == 0) return false;
  }
  return live_n > 0;
}

std::array<bool, kNumClasses> RangeSheet::locked_classes() const {
  std::array<bool, kNumClasses> out{};
  for (int k = 0; k < kNumClasses; ++k) out[size_t(k)] = class_has_lock(k);
  return out;
}

// ---- Preflop hand orders & Top-X % / From–To slider -------------------------------------------------------

std::string RangeSheet::top_undo_label() const {
  if (from_to_mode_ || top_from_ > 0.0)
    return "Range " + format_pct_field(top_from_) + "%–" + format_pct_field(top_to_) + "%";
  return "Top " + format_pct_field(top_to_) + "%";
}

bool RangeSheet::set_hand_order(std::string id, std::string title, const std::array<int, kNumClasses>& order) {
  hand_order_id_ = std::move(id);
  hand_order_title_ = std::move(title);
  hand_order_ = order;
  if (slider_applied_) {
    const SliderState cur_s = current_slider_state();
    const float aw = brush_ > 0.0f ? brush_ : 1.0f;
    replace(range_from_hand_order(hand_order_, top_from_, top_to_, aw, weights_, suit_masks_, &locked_),
            "Order: " + hand_order_title_, cur_s, cur_s);
  }
  return true;
}

void RangeSheet::set_hand_order_identity(std::string id, std::string title) {
  hand_order_id_ = std::move(id);
  hand_order_title_ = std::move(title);
}

bool RangeSheet::reset_hand_order() {
  const auto& def = default_hand_order();
  return set_hand_order(def.id, def.title, def.order);
}

FieldCheck RangeSheet::paste_hand_order(std::string_view text, int* parsed_count) {
  const HandOrderParse p = parse_hand_order(text);
  if (!p.ok) {
    FieldCheck c;
    c.state = FieldState::kError;
    c.message = p.error;
    return c;
  }
  if (parsed_count) *parsed_count = p.parsed_count;
  set_hand_order("custom", "Custom (pasted)", p.order);
  return {};
}

void RangeSheet::set_from_to_mode(bool on) {
  if (from_to_mode_ == on) return;
  end_text();
  end_slider();
  if (!on && top_from_ > 0.0 && slider_applied_) {
    const SliderState before_s = current_slider_state();
    from_to_mode_ = false;
    top_from_ = 0.0;
    const SliderState after_s{0.0, top_to_, true, false};
    const float aw = brush_ > 0.0f ? brush_ : 1.0f;
    std::vector<float> next = range_from_hand_order(hand_order_, 0.0, top_to_, aw, weights_, suit_masks_, &locked_);
    replace(std::move(next), top_undo_label(), after_s, before_s);
    return;
  }
  from_to_mode_ = on;
  if (!on) top_from_ = 0.0;
}

std::string RangeSheet::top_from_text() const { return format_pct_field(top_from_); }
std::string RangeSheet::top_to_text() const { return format_pct_field(top_to_); }

void RangeSheet::set_top_range(double from_pct, double to_pct, bool coalesce) {
  end_text();
  if (!coalesce) end_slider();
  from_pct = std::clamp(std::round(from_pct * 10.0) / 10.0, 0.0, 100.0);
  to_pct = std::clamp(std::round(to_pct * 10.0) / 10.0, 0.0, 100.0);
  if (!from_to_mode_) from_pct = 0.0;
  if (to_pct < from_pct) to_pct = from_pct;

  const SliderState before_s = current_slider_state();
  const SliderState after_s{from_pct, to_pct, true, from_to_mode_};
  const float aw = brush_ > 0.0f ? brush_ : 1.0f;
  std::vector<float> next =
      range_from_hand_order(hand_order_, from_pct, to_pct, aw, weights_, suit_masks_, &locked_);
  if (coalesce) {
    if (!slider_before_) {
      slider_before_ = weights_;
      slider_before_state_ = before_s;
    }
    apply_slider_state(after_s);
    if (next != weights_) {
      weights_ = std::move(next);
      refresh_text();
    }
  } else {
    top_from_ = from_pct;
    top_to_ = to_pct;
    const std::string label = top_undo_label();
    replace(std::move(next), label, after_s, before_s);
  }
}

void RangeSheet::end_slider() {
  if (!slider_before_) return;
  auto before = std::move(*slider_before_);
  const SliderState before_s = slider_before_state_;
  slider_before_.reset();
  if (before == weights_) {
    apply_slider_state(before_s);
    return;
  }
  const SliderState after_s = current_slider_state();
  auto after = weights_;
  undo_.push(
      top_undo_label(),
      [this, before, before_s] {
        weights_ = before;
        apply_slider_state(before_s);
        refresh_text();
      },
      [this, after, after_s] {
        weights_ = after;
        apply_slider_state(after_s);
        refresh_text();
      });
}

void RangeSheet::step_top(bool is_from, int direction) {
  const double delta = direction > 0 ? 1.0 : direction < 0 ? -1.0 : 0.0;
  double f = top_from_;
  double t = top_to_;
  if (is_from && from_to_mode_) {
    f = std::clamp(f + delta, 0.0, t);
  } else {
    t = std::clamp(t + delta, from_to_mode_ ? f : 0.0, 100.0);
  }
  set_top_range(f, t, false);
}

bool RangeSheet::set_top_text(bool is_from, const std::string& text) {
  std::string s = text;
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  if (!s.empty() && s.back() == '%') s.pop_back();
  const char* begin = s.c_str();
  while (*begin && std::isspace(static_cast<unsigned char>(*begin))) ++begin;
  char* end = nullptr;
  const double v = std::strtod(begin, &end);
  while (end && *end && std::isspace(static_cast<unsigned char>(*end))) ++end;
  if (end == begin || !end || *end != '\0' || !std::isfinite(v)) return false;
  const double clamped = std::clamp(v, 0.0, 100.0);
  if (is_from && from_to_mode_) {
    set_top_range(clamped, std::max(clamped, top_to_), false);
  } else {
    set_top_range(from_to_mode_ ? std::min(top_from_, clamped) : 0.0, clamped, false);
  }
  return true;
}

// ---- Swap with the other seat -----------------------------------------------------------------------------

bool RangeSheet::swap_with_other() {
  if (!has_other_seat()) return false;
  end_text();
  end_slider();
  auto before_w = weights_;
  auto before_o = other_weights_;
  if (before_w == before_o) return false;
  const SliderState before_s = current_slider_state();
  const SliderState after_s{top_from_, top_to_, false, from_to_mode_};
  // This seat's locked combos keep their weight; the other seat takes this seat's whole range.
  std::vector<float> incoming = other_weights_;
  keep_locked(incoming);
  other_weights_ = weights_;
  weights_ = std::move(incoming);
  apply_slider_state(after_s);
  auto after_w = weights_;
  auto after_o = other_weights_;
  undo_.push(
      "Swap Ranges",
      [this, before_w, before_o, before_s] {
        weights_ = before_w;
        other_weights_ = before_o;
        apply_slider_state(before_s);
        refresh_text();
      },
      [this, after_w, after_o, after_s] {
        weights_ = after_w;
        other_weights_ = after_o;
        apply_slider_state(after_s);
        refresh_text();
      });
  refresh_text();
  return true;
}

std::string RangeSheet::other_result() const { return gs::api::format_range(other_weights_); }

// ---- Pull-down menus --------------------------------------------------------------------------------------

std::vector<RangeSheet::Menu> RangeSheet::menus() const {
  std::vector<Menu> out = {
      {"File", {{"Save Current Range…", "sheet.save"}, {"Show Ranges Folder", "sheet.ranges_folder"}}},
      {"Copy / Paste", {{"Copy Range", "sheet.copy"}, {"Paste Range", "sheet.paste"}}},
  };
  if (feature_available(Feature::kRangeHandOrders))
    out.push_back({"Preflop orders",
                   {{"Save Current Preflop Order…", "sheet.order.save"},
                    {"Copy Current Preflop Order", "sheet.order.copy"},
                    {"Paste Preflop Order", "sheet.order.paste"},
                    {"Reset to Default", "sheet.order.reset"}}});
  std::vector<MenuItem> sel = {
      {"Select All", "sheet.all"},
      {"Select None", "sheet.clear"},
      {"Invert", "sheet.invert"},
      {"Undo", "sheet.undo", can_undo()},
      {"Redo", "sheet.redo", can_redo()},
  };
  if (feature_available(Feature::kRangeSuits)) {
    sel.push_back({"Lock In-Range Combos", "sheet.lock.in_range", true});
    sel.push_back({"Unlock All Combos", "sheet.lock.unlock_all", locked_count() > 0});
    sel.push_back({"Reset Suit Filter", "sheet.suits.reset", suits_filtered()});
  }
  out.push_back({"Selection", std::move(sel)});
  out.push_back({"View", {{"Weights in Cells", "sheet.weights", true, show_weights_}}});
  if (feature_available(Feature::kRangeArithmetic))
    out.push_back({"Range Arithmetic",
                   {{"Add the Clipboard Range (+)", "sheet.arith.add"},
                    {"Subtract the Clipboard Range (−)", "sheet.arith.sub"},
                    {"Maximum of Both", "sheet.arith.max"},
                    {"Minimum of Both", "sheet.arith.min"}}});
  return out;
}

// ---- Text box, invert, clear, select_all, replace_text ----------------------------------------------------

FieldCheck RangeSheet::set_text(const std::string& text) {
  end_slider();
  text_ = text;
  if (blank(text)) {  // an empty box is the empty range
    text_check_ = {};
    text_check_.state = FieldState::kEmpty;
    if (!text_before_) {
      text_before_ = weights_;
      text_before_state_ = current_slider_state();
    }
    slider_applied_ = false;
    weights_.assign(size_t(kNumCombos), 0.0f);
    return text_check_;
  }
  const RangeImportResult r = import_range_text(text);
  if (!r.ok || r.weights.size() != size_t(kNumCombos)) {
    text_check_ = {};
    text_check_.state = FieldState::kError;
    text_check_.message = r.error;
    std::tie(text_check_.error_pos, text_check_.error_len) = range_error_span(text, r.error);
    return text_check_;
  }
  text_check_ = {};
  if (!text_before_) {
    text_before_ = weights_;
    text_before_state_ = current_slider_state();
  }
  slider_applied_ = false;
  std::vector<float> w = r.weights;
  keep_locked(w);  // locked combos keep their weight, as with every other edit
  weights_ = std::move(w);
  return text_check_;
}

void RangeSheet::keep_locked(std::vector<float>& w) const {
  for (size_t c = 0; c < size_t(kNumCombos) && c < w.size(); ++c)
    if (locked_[c] != 0) w[c] = weights_[c];
}

void RangeSheet::end_text() {
  if (!text_before_) return;
  auto before = std::move(*text_before_);
  const SliderState before_s = text_before_state_;
  text_before_.reset();
  if (before == weights_) {
    slider_applied_ = before_s.applied;
    return;
  }
  const SliderState after_s{top_from_, top_to_, false, from_to_mode_};
  auto after = weights_;
  undo_.push(
      "Typing",
      [this, before, before_s] {
        weights_ = before;
        apply_slider_state(before_s);
        refresh_text();
      },
      [this, after, after_s] {
        weights_ = after;
        apply_slider_state(after_s);
        refresh_text();
      });
}

bool RangeSheet::invert() {
  std::vector<float> w = weights_;
  for (size_t c = 0; c < size_t(kNumCombos); ++c) {
    if (locked_[c] != 0) continue;
    w[c] = 1.0f - clamp_weight(w[c]);
  }
  replace(std::move(w), "Invert");
  return true;
}

bool RangeSheet::clear() {
  std::vector<float> w = weights_;
  for (size_t c = 0; c < size_t(kNumCombos); ++c) {
    if (locked_[c] != 0) continue;
    w[c] = 0.0f;
  }
  replace(std::move(w), "Clear");
  return true;
}

bool RangeSheet::select_all() {
  std::vector<float> w = weights_;
  for (size_t c = 0; c < size_t(kNumCombos); ++c) {
    if (locked_[c] != 0) continue;
    w[c] = 1.0f;
  }
  replace(std::move(w), "Select All");
  return true;
}

FieldCheck RangeSheet::replace_text(const std::string& text, const std::string& label) {
  end_text();
  end_slider();
  const RangeImportResult r = import_range_text(text);
  if (!r.ok || r.weights.size() != size_t(kNumCombos)) {
    FieldCheck c;
    c.state = FieldState::kError;
    c.message = r.ok ? std::string("not a range") : r.error;
    return c;
  }
  std::vector<float> w = r.weights;
  keep_locked(w);  // From clipboard / Load Range: locked combos keep their weight
  if (w == weights_) {
    slider_applied_ = false;
    refresh_text();  // nothing to undo; the box still shows the range formatted
  } else {
    replace(std::move(w), label);
  }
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
    t.locked = !t.blocked && locked_[size_t(t.combo)] != 0;
    t.suit_match = combo_matches_suits(t.combo, suit_masks_);
    v.push_back(t);
  }
  std::stable_sort(v.begin(), v.end(), [](const ComboTile& a, const ComboTile& b) {
    return tile_slot(a.combo) < tile_slot(b.combo);
  });
  return v;
}

bool RangeSheet::undo() {
  end_text();
  end_slider();
  return undo_.undo();
}

bool RangeSheet::redo() {
  end_text();
  end_slider();
  return undo_.redo();
}

std::string RangeSheet::caption() const { return range_caption(weights_, board_); }

std::string RangeSheet::result() const { return gs::api::format_range(weights_); }

bool RangeSheet::changed() const { return weights_ != opened_ || other_weights_ != other_opened_; }

}  // namespace gs::app
