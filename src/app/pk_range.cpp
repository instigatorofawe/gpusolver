#include "app/pk_range.hpp"

#include <algorithm>
#include <cmath>

#include "app/format.hpp"

namespace gs::app {

namespace {
bool live(int combo, CardMask board) { return (combo_mask(combo) & board) == 0; }
bool is_locked(const std::vector<uint8_t>* locked, int combo) {
  return locked && size_t(combo) < locked->size() && (*locked)[size_t(combo)] != 0;
}
float weight_at(std::span<const float> w, int combo) {
  return size_t(combo) < w.size() ? w[size_t(combo)] : 0.0f;
}
}  // namespace

float clamp_weight(float w) {
  if (!(w == w)) return 0;  // NaN
  return std::clamp(w, 0.0f, 1.0f);
}

std::optional<float> brush_preset(int index) {
  if (index < 0 || index >= int(kBrushPresets.size())) return std::nullopt;
  return kBrushPresets[size_t(index)];
}

std::array<double, kNumClasses> class_weights(std::span<const float> w, CardMask board) {
  std::array<double, kNumClasses> out{};
  const auto& classes = class_table();
  for (int k = 0; k < kNumClasses; ++k) {
    double sum = 0;
    int n = 0;
    for (int i = 0; i < classes[size_t(k)].count; ++i) {
      const int c = classes[size_t(k)].combos[size_t(i)];
      if (!live(c, board)) continue;
      sum += double(weight_at(w, c));
      ++n;
    }
    out[size_t(k)] = n > 0 ? sum / n : 0;
  }
  return out;
}

std::array<int, kNumClasses> live_combo_counts(CardMask board) {
  std::array<int, kNumClasses> out{};
  const auto& classes = class_table();
  for (int k = 0; k < kNumClasses; ++k)
    for (int i = 0; i < classes[size_t(k)].count; ++i) out[size_t(k)] += live(classes[size_t(k)].combos[size_t(i)], board);
  return out;
}

bool combo_matches_suits(int combo, std::span<const uint8_t> suit_masks) {
  if (suit_masks.empty() || combo < 0 || combo >= kNumCombos) return true;
  const ComboCards cc = combo_table()[size_t(combo)];
  const int s0 = card_suit(cc.hi);
  const int s1 = card_suit(cc.lo);
  const uint8_t m0 = suit_masks[0] & 0x0Fu;
  const uint8_t m1 = suit_masks.size() > 1 ? (suit_masks[1] & 0x0Fu) : 0x0Fu;
  if (card_rank(cc.hi) == card_rank(cc.lo)) {
    // Pair: cards are unordered, so either assignment satisfies the two suit rows.
    const bool direct = ((m0 & (1u << s0)) != 0) && ((m1 & (1u << s1)) != 0);
    const bool swapped = ((m0 & (1u << s1)) != 0) && ((m1 & (1u << s0)) != 0);
    return direct || swapped;
  }
  return ((m0 & (1u << s0)) != 0) && ((m1 & (1u << s1)) != 0);
}

bool paint_class(std::vector<float>& w, int cls, float weight, CardMask board, const std::vector<uint8_t>* locked,
                 std::span<const uint8_t> suit_masks) {
  if (cls < 0 || cls >= kNumClasses) return false;
  if (w.size() < size_t(kNumCombos)) w.resize(size_t(kNumCombos), 0.0f);
  weight = clamp_weight(weight);
  const HandClassInfo& k = class_table()[size_t(cls)];
  bool changed = false;
  for (int i = 0; i < k.count; ++i) {
    const int c = k.combos[size_t(i)];
    if (!live(c, board) || is_locked(locked, c) || !combo_matches_suits(c, suit_masks)) continue;
    if (w[size_t(c)] != weight) w[size_t(c)] = weight, changed = true;
  }
  return changed;
}

double range_combos(std::span<const float> w, CardMask board) {
  double s = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (live(c, board)) s += double(weight_at(w, c));
  return s;
}

std::vector<int> classes_in_rect(int a, int b) {
  std::vector<int> out;
  if (a < 0 || a >= kNumClasses || b < 0 || b >= kNumClasses) return out;
  const int r0 = std::min(a / kGridSize, b / kGridSize), r1 = std::max(a / kGridSize, b / kGridSize);
  const int c0 = std::min(a % kGridSize, b % kGridSize), c1 = std::max(a % kGridSize, b % kGridSize);
  for (int r = r0; r <= r1; ++r)
    for (int c = c0; c <= c1; ++c) out.push_back(class_at(r, c));
  return out;
}

// ---- RangeStroke ------------------------------------------------------------------------------------------

bool RangeStroke::press(std::vector<float>& w, int cls, float brush, bool erase, bool rect, CardMask board,
                        const std::vector<uint8_t>* locked, std::span<const uint8_t> suit_masks) {
  if (w.size() < size_t(kNumCombos)) w.resize(size_t(kNumCombos), 0.0f);
  active_ = true;
  rect_ = rect;
  before_ = w;
  anchor_ = cls;
  last_ = cls;
  weight_ = erase ? 0.0f : clamp_weight(brush);
  if (cls < 0 || cls >= kNumClasses) return false;
  // A click on a class whose target (live, unlocked, suit-matching) combos are already at the brush weight
  // toggles them off (not for rectangles or the eraser).
  if (!rect && !erase && weight_ > 0) {
    const HandClassInfo& info = class_table()[size_t(cls)];
    int matched = 0;
    bool all_at_brush = true;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (!live(c, board) || is_locked(locked, c) || !combo_matches_suits(c, suit_masks)) continue;
      ++matched;
      if (std::fabs(double(w[size_t(c)]) - double(weight_)) >= 1e-6) all_at_brush = false;
    }
    if (matched > 0 && all_at_brush) {
      weight_ = 0.0f;  // drag continues erasing, matching single-click toggle-off
      return paint_class(w, cls, 0.0f, board, locked, suit_masks);
    }
  }
  return paint_class(w, cls, weight_, board, locked, suit_masks);
}

bool RangeStroke::drag(std::vector<float>& w, int cls, CardMask board, const std::vector<uint8_t>* locked,
                       std::span<const uint8_t> suit_masks) {
  if (!active_ || cls < 0 || cls >= kNumClasses || cls == last_) return false;
  last_ = cls;
  if (!rect_) return paint_class(w, cls, weight_, board, locked, suit_masks);
  // Rectangle: restart from the weights before the stroke, then paint anchor..cls.
  const std::vector<float> current = w;
  w = before_;
  for (const int k : classes_in_rect(anchor_, cls)) paint_class(w, k, weight_, board, locked, suit_masks);
  return w != current;
}

std::optional<RangeStroke::Undo> RangeStroke::end(const std::vector<float>& w) {
  if (!active_) return std::nullopt;
  active_ = false;
  std::optional<Undo> u;
  if (w != before_) u = Undo{std::move(before_), w};
  before_.clear();
  anchor_ = last_ = -1;
  rect_ = false;
  return u;
}

// ---- Display ----------------------------------------------------------------------------------------------

std::vector<RangeCell> range_cells(std::span<const float> w, CardMask board) {
  const auto weights = class_weights(w, board);
  const auto livec = live_combo_counts(board);
  std::vector<RangeCell> out(static_cast<size_t>(kNumClasses));
  for (int k = 0; k < kNumClasses; ++k) {
    RangeCell& c = out[size_t(k)];
    c.label = class_table()[size_t(k)].name;
    c.weight = float(std::clamp(weights[size_t(k)], 0.0, 1.0));
    c.blocked = livec[size_t(k)] == 0;
    if (c.weight > 0 && c.weight < 1) c.weight_text = NumberFormat::fraction(c.weight);
    if (c.blocked) {
      c.description = c.label + ": blocked by the board";
    } else {
      c.description = c.label + ": weight " + NumberFormat::percent(c.weight) + ", " +
                      NumberFormat::fixed(c.weight * livec[size_t(k)], 1) + " of " +
                      std::to_string(livec[size_t(k)]) + " combos";
    }
  }
  return out;
}

std::string range_caption(std::span<const float> w, CardMask board) {
  const double combos = range_combos(w, board);
  int live_total = 0;
  for (int c = 0; c < kNumCombos; ++c) live_total += live(c, board);
  return NumberFormat::fixed(combos, 1) + " combos (" +
         NumberFormat::percent(live_total > 0 ? combos / live_total : 0) + ")";
}

}  // namespace gs::app
