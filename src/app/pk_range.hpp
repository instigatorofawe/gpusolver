// C3' app core, PokerUI port (S1 components): range painting for the RangeGrid component (gui.md §2.4,
// §5.2). A range is 1326 weights in engine combo order (cards.hpp); the grid shows and paints the 169
// classes. Port of the SwiftUI app's PokerUI RangeBrush / RangePaint and RangeGrid's stroke handling
// (git show b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/RangeGrid.swift).
//
// Input model (the component reports, this decides):
//   press on a class        paints it with the brush; a click on a class already at the brush weight clears it
//   drag                    paints every class the pointer enters with the same weight as the press
//   ⌥ (Alt) held at press   erases (weight 0) for the whole stroke
//   ⇧ (Shift) held at press rectangle: the classes between the press and the pointer, re-painted as it moves
//   keyboard                arrows move the focus cell; Space / Return paint it; Delete / Backspace erase it;
//                           0-4 choose the brush presets 0 / 25 / 50 / 75 / 100 %
// Each stroke (press to release) is one undo step: RangeStroke::end() returns the weights before and after.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "app/cards.hpp"

namespace gs::app {

inline constexpr std::array<float, 5> kBrushPresets = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};
float clamp_weight(float w);  // to [0, 1]; NaN -> 0
// Brush preset `index` (the keys 0-4); out of range -> nullopt.
std::optional<float> brush_preset(int index);

// Mean weight of each class over its live combos (169 values, grid order; 0 for fully blocked classes).
std::array<double, kNumClasses> class_weights(std::span<const float> weights, CardMask board);
// Number of live combos per class (0 = fully blocked by the board).
std::array<int, kNumClasses> live_combo_counts(CardMask board);
// Returns true when `combo` satisfies the per-card suit masks (`suit_masks[k]` is a 4-bit mask over
// c=0, d=1, h=2, s=3; empty span = every combo matches). For pairs (unordered cards), either assignment
// (hi->row0, lo->row1) or (lo->row0, hi->row1) matches; for non-pairs, higher rank uses row 0 and lower
// rank uses row 1.
bool combo_matches_suits(int combo, std::span<const uint8_t> suit_masks);
// Sets every live, unlocked, suit-matching combo of `cls` to `weight`; returns whether anything changed.
// `locked` (1326 bytes, non-zero = locked) may be null; `suit_masks` empty = all suits.
bool paint_class(std::vector<float>& weights, int cls, float weight, CardMask board,
                 const std::vector<uint8_t>* locked = nullptr, std::span<const uint8_t> suit_masks = {});
// Weighted combos of the range (board-blocked combos excluded).
double range_combos(std::span<const float> weights, CardMask board);
// The classes of the grid rectangle spanned by cells `a` and `b` (inclusive), grid order.
std::vector<int> classes_in_rect(int a, int b);

// One press-drag-release on the grid.
class RangeStroke {
 public:
  struct Undo {
    std::vector<float> before, after;
  };
  // A press on `cls` with the brush `brush`; `erase` (⌥) paints 0, `rect` (⇧) starts a rectangle.
  // Returns whether the weights changed.
  bool press(std::vector<float>& weights, int cls, float brush, bool erase, bool rect, CardMask board,
             const std::vector<uint8_t>* locked = nullptr, std::span<const uint8_t> suit_masks = {});
  // The pointer entered `cls` while pressed. Returns whether the weights changed.
  bool drag(std::vector<float>& weights, int cls, CardMask board, const std::vector<uint8_t>* locked = nullptr,
            std::span<const uint8_t> suit_masks = {});
  // Release: the undo step, or nullopt when nothing changed (or no stroke was active).
  std::optional<Undo> end(const std::vector<float>& weights);
  bool active() const { return active_; }
  float weight() const { return weight_; }    // the weight this stroke paints
  int anchor() const { return anchor_; }      // the pressed class
  int last() const { return last_; }          // the class painted last (rectangle: the far corner)
  bool rectangle() const { return rect_; }

 private:
  bool active_ = false, rect_ = false;
  float weight_ = 1;
  int anchor_ = -1, last_ = -1;
  std::vector<float> before_;
};

// Display data of the 169 cells (grid order) for the RangeGrid component.
struct RangeCell {
  std::string label;        // "AKs"
  float weight = 0;         // mean weight of the live combos, 0..1 (the fill height)
  bool blocked = false;     // every combo touches the board: hatched, not paintable
  std::string weight_text;  // "0.50" for partial weights (0 < w < 1), else ""
  std::string description;  // "AKs: weight 50.0%, 2.0 of 4 combos" (accessibility)
};
std::vector<RangeCell> range_cells(std::span<const float> weights, CardMask board);
// "412.0 combos (31.1%)": weighted combos and their share of the live combos.
std::string range_caption(std::span<const float> weights, CardMask board);

}  // namespace gs::app
