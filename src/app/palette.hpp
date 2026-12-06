// C3' app core: presentation model (contract C6, docs/design/gui_presentation.md §1-3, §6; gui.md §2.13).
// Action colours keyed by (action kind, pot fraction), never by list position; band order; value heat
// scales. Pure values: the Slint adapter turns Rgb into slint::Color, exporters use the hex form.
// Port of the SwiftUI app's SuiteCore/ActionPalette.swift (git show b845c16:apps/mac/...).
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

// sRGB, components 0..1.
struct Rgb {
  double r = 0, g = 0, b = 0;
  static std::optional<Rgb> from_hex(std::string_view hex);  // "#3B78C9" or "3B78C9"
  std::string hex() const;                                   // "#3B78C9"
  double luminance() const;                                  // WCAG relative luminance
  double contrast(const Rgb& o) const;                       // WCAG contrast ratio 1..21
  Rgb legible_text() const;                                  // black or white, whichever contrasts more
  Rgb mix(const Rgb& o, double t) const;
  uint32_t argb() const;  // 0xFFRRGGBB (slint::Color::from_argb_encoded)
  bool operator==(const Rgb&) const = default;
};

// C6 §1 palette keys; `key_name` is the settings-override spelling ("bet.le50").
enum class PaletteKey : uint8_t {
  kFold,
  kCheck,
  kCall,
  kBetLE25,
  kBetLE50,
  kBetLE80,
  kBetLE125,
  kBetOver,
  kAllIn
};
inline constexpr int kNumPaletteKeys = 9;
std::string_view key_name(PaletteKey k);
std::optional<PaletteKey> key_from_name(std::string_view name);
// Absolute shade of a bet or raise by pot fraction (upper bounds inclusive): <=25%, <=50%, <=80%, <=125%,
// over.
PaletteKey shade_for_pot_fraction(double f);

enum class PalettePreset : uint8_t { kClassic, kColourBlind };
enum class SizeShading : uint8_t { kAbsolute, kRelative };  // ours / Pio's (relative to the node's sizes)
enum class BandOrder : uint8_t { kAggressiveFirst, kEngine };

// Display order of a node's actions as indices into the engine list. Pio order: all-in, bets / raises by
// size descending, check / call, fold. Data arrays stay in engine order; views permute.
std::vector<int> band_permutation(const gs::api::ActionVec& actions, BandOrder order);

// Value heat maps (C6 §3): sequential (dark blue -> teal -> yellow) for Range, diverging
// (purple <- grey -> green) for EV, Equity, EQR, Compare EV; "Pio heat" preset red -> yellow -> green.
struct HeatScale {
  enum class Kind : uint8_t { kSequential, kDiverging };
  enum class Palette : uint8_t { kStandard, kPio };
  Kind kind = Kind::kSequential;
  double lower = 0, upper = 1, centre = 0;
  Palette palette = Palette::kStandard;

  // Per-node scale from the values present: sequential min..max, diverging symmetric around `centre`.
  static HeatScale fitting(const std::vector<double>& values, Kind kind, double centre = 0,
                           Palette palette = Palette::kStandard);
  double position(double v) const;  // 0..1, clamped
  Rgb color(double v) const;
  Rgb color_at(double t) const;
};

class ActionPalette {
 public:
  PalettePreset preset = PalettePreset::kClassic;
  SizeShading shading = SizeShading::kAbsolute;
  // Overrides: a key name ("bet.le50") or an exact size ("bet:75%") -> colour.
  std::map<std::string, Rgb, std::less<>> overrides;
  // S2 (U4b): the heat-map palette of the value views (Settings ▸ Appearance ▸ heat palette, C6 §3). It
  // rides along with the action palette, so every view that gets the palette (GridAppearance, GridOptions)
  // has it.
  HeatScale::Palette heat = HeatScale::Palette::kStandard;

  Rgb color(PaletteKey k) const;
  static PaletteKey key(const gs::api::Action& a);
  // Colours of a node's actions in the given (engine) order. Relative shading spreads the node's bets and
  // raises over the ramp in size order; a lone bet gets the middle shade.
  std::vector<Rgb> colors(const gs::api::ActionVec& actions) const;
};

}  // namespace gs::app
