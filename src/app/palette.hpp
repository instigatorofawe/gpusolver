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

// Application chrome theme (UX-2a, docs/design/ux_tokens.md): Light (the approved token sheet's light chrome)
// and Dark (today's chrome, tokenised). Settings default to Light; until the layout packages migrate the
// screens only the token layer (ui/tokens/) follows it.
enum class UiTheme : uint8_t { kLight, kDark };

enum class PalettePreset : uint8_t { kClassic, kColourBlind, kWarm };
enum class SizeShading : uint8_t { kAbsolute, kRelative };  // ours / Pio's (relative to the node's sizes)
enum class BandOrder : uint8_t { kAggressiveFirst, kEngine };

// Recommended action palette preset for a UI theme (Warm for Light, Classic for Dark). Settings keep
// Classic as their default until the layout packages switch the screens to the light chrome.
PalettePreset default_palette_preset(UiTheme theme);

// Display order of a node's actions as indices into the engine list. Pio order: all-in, bets / raises by
// size descending, check / call, fold. Data arrays stay in engine order; views permute.
std::vector<int> band_permutation(const gs::api::ActionVec& actions, BandOrder order);

// Value heat maps (C6 §3; UX-2a docs/design/ux_tokens.md): sequential (dark blue -> teal -> yellow) for
// Range, diverging (purple <- grey -> green) for EV, Equity, EQR, Compare EV; "Red–green" (9 stops red ->
// orange -> yellow -> green, settings value "red-green") and "Yellow range" (grey -> #FFFF00, the Range
// view of the light theme; wired by the layout packages).
struct HeatScale {
  enum class Kind : uint8_t { kSequential, kDiverging };
  enum class Palette : uint8_t { kStandard, kRedGreen, kYellowRange };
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

// Recommended value heat-map palette for a UI theme (Red–green for Light, Standard for Dark).
HeatScale::Palette default_heat_palette(UiTheme theme);

// Design-token data colours (docs/design/ux_tokens.md §2.5).
const std::array<Rgb, 6>& warm_bet_ramp();         // s0 (#E9967A) .. s5 (#9F4236), Warm relative shading
const std::array<Rgb, 9>& red_green_heat_stops();  // 9 EV/Equity stops (#EC2627 .. #2AB44C)
Rgb yellow_range_in_color();                       // #FFFF00
Rgb not_in_range_color(UiTheme theme);             // #666666 (light) / #4A4A4A (dark)
Rgb not_in_range_pair_color(UiTheme theme);        // #888888 (light) / #5E5E5E (dark)
// Suit colours by deck (clubs, diamonds, hearts, spades; the order of cards.hpp): four-colour = the token
// sheet's hues (decision 12); two-colour = black and the red of the card components (pk_cards.cpp).
std::array<Rgb, 4> deck_suit_colors(bool four_colour);

// Pair of action fill colour and its computed WCAG label ink (black unless white contrasts higher).
struct ActionSwatch {
  Rgb fill;
  Rgb ink;
  bool operator==(const ActionSwatch&) const = default;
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

  static ActionPalette for_theme(UiTheme theme);

  Rgb color(PaletteKey k) const;
  // Per-action label ink (user decision 10, 2026-12-07): black unless white has the higher WCAG relative
  // luminance contrast ratio; recomputed from the current preset and overrides on every query.
  Rgb label_ink(PaletteKey k) const;
  ActionSwatch swatch(PaletteKey k) const;
  static PaletteKey key(const gs::api::Action& a);
  // Colours of a node's actions in the given (engine) order. Relative shading spreads the node's bets and
  // raises over the ramp in size order (for kWarm: s0..s(max(3, n-1)) capped at s5; otherwise middle shade
  // for a lone bet and evenly across kRamp).
  std::vector<Rgb> colors(const gs::api::ActionVec& actions) const;
  std::vector<Rgb> label_inks(const gs::api::ActionVec& actions) const;
  std::vector<ActionSwatch> swatches(const gs::api::ActionVec& actions) const;
};

}  // namespace gs::app
