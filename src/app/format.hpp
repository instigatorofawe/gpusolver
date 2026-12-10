// C3' app core: the one number formatter (gui.md §1.2 principle 4, §2.13 "Numbers"). Chips 2 decimals for
// EV and 1 for amounts, percentages 1 decimal. Locale-independent for now ('.' decimal point); a locale
// setting belongs to S1's Settings ▸ Data presentation.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace gs::app {

enum class Units : uint8_t { kChips, kPotPercent, kBigBlinds };

struct NumberFormat {
  Units units = Units::kChips;
  double big_blind = 2;  // chips per bb (gs.spot/2 game.bb; see spot_big_blind())

  static std::string fixed(double v, int decimals);               // "12.35"; "-" for NaN
  static std::string percent(double fraction, int decimals = 1);  // 0.271 -> "27.1%"
  static std::string thousands(int64_t v);                        // 1980 -> "1,980"
  static std::string bytes(uint64_t b);  // "1.72 GB" (decimal units, as the Tree block)
  static std::string seconds(double s);  // "31.4 s", "2 min 05 s"
  // Cell action numbers (C6 §5): "0.39" (two decimals, leading zero kept).
  static std::string fraction(double f);

  // An amount (bet size, pot) in the current units; `pot` is the reference for kPotPercent.
  std::string amount(double chips, double pot) const;
  // An EV in the current units (2 decimals in chips, 1 in % pot / bb).
  std::string ev(double chips, double pot) const;
  // MC19 (gui_contracts.md §4.17): an EV's standard error in the current units, two decimals in every unit:
  // "±0.05" (chips), "±1.00%" (% pot), "±0.05 bb"; "±?" when there is no estimate (not finite).
  std::string ev_se(double chips, double pot) const;
  // An EV with its standard error, "3.2 bb ±0.05 bb"; without one (nullopt) just ev(). An uncertain one
  // (ev_uncertain()) starts with "~".
  std::string ev_pm(double chips, std::optional<double> se, double pot) const;
  // An EV whose standard error is above kEvUncertainBb big blinds (or not finite) is uncertain: the app greys
  // or marks it.
  static constexpr double kEvUncertainBb = 0.2;
  bool ev_uncertain(std::optional<double> se) const;
  bool operator==(const NumberFormat&) const = default;
};

// Chips per big blind of a spot: game.bb of a gs.spot/2 document (or of the "spot" of a gs.spotdoc/2).
// `fallback` when the text is not JSON or has no positive finite game.bb.
double spot_big_blind(const std::string& spot_json, double fallback = 2);

}  // namespace gs::app
