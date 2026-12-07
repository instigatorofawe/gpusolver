#include "app/palette.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>

namespace gs::app {

std::optional<Rgb> Rgb::from_hex(std::string_view hex) {
  if (!hex.empty() && hex.front() == '#') hex.remove_prefix(1);
  if (hex.size() != 6) return std::nullopt;
  uint32_t v = 0;
  for (const char c : hex) {
    int d;
    if (c >= '0' && c <= '9')
      d = c - '0';
    else if (c >= 'a' && c <= 'f')
      d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      d = c - 'A' + 10;
    else
      return std::nullopt;
    v = v * 16 + uint32_t(d);
  }
  return Rgb{double(v >> 16 & 0xFF) / 255, double(v >> 8 & 0xFF) / 255, double(v & 0xFF) / 255};
}

namespace {
int channel(double x) { return int(std::lround(std::clamp(x, 0.0, 1.0) * 255)); }
Rgb hex(const char* s) { return *Rgb::from_hex(s); }
}  // namespace

std::string Rgb::hex() const {
  char buf[8];
  std::snprintf(buf, sizeof buf, "#%02X%02X%02X", channel(r), channel(g), channel(b));
  return buf;
}

uint32_t Rgb::argb() const {
  return 0xFF000000u | uint32_t(channel(r)) << 16 | uint32_t(channel(g)) << 8 | uint32_t(channel(b));
}

double Rgb::luminance() const {
  auto lin = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
  return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b);
}

double Rgb::contrast(const Rgb& o) const {
  const double a = luminance(), c = o.luminance();
  return (std::max(a, c) + 0.05) / (std::min(a, c) + 0.05);
}

Rgb Rgb::legible_text() const {
  const Rgb black{0, 0, 0}, white{1, 1, 1};
  return contrast(black) >= contrast(white) ? black : white;
}

Rgb Rgb::mix(const Rgb& o, double t) const {
  return {r + (o.r - r) * t, g + (o.g - g) * t, b + (o.b - b) * t};
}

namespace {
constexpr std::array<std::string_view, kNumPaletteKeys> kKeyNames = {
    "fold", "check", "call", "bet.le25", "bet.le50", "bet.le80", "bet.le125", "bet.over", "allin"};
constexpr std::array<PaletteKey, 5> kRamp = {PaletteKey::kBetLE25, PaletteKey::kBetLE50, PaletteKey::kBetLE80,
                                             PaletteKey::kBetLE125, PaletteKey::kBetOver};

const std::array<Rgb, kNumPaletteKeys>& preset_colors(PalettePreset p) {
  static const std::array<Rgb, kNumPaletteKeys> classic = {hex("#3B78C9"), hex("#3DA35D"), hex("#2C8048"),
                                                           hex("#F09A7A"), hex("#E5674A"), hex("#D13A33"),
                                                           hex("#A8212B"), hex("#7A1420"), hex("#4A0A12")};
  static const std::array<Rgb, kNumPaletteKeys> colour_blind = {
      hex("#0072B2"), hex("#009E73"), hex("#00745A"), hex("#F5C27A"), hex("#E69F00"),
      hex("#D55E00"), hex("#9E4A00"), hex("#6B3300"), hex("#3A2200")};
  // Warm (docs/design/ux_tokens.md §2.5, approved 2026-12-07): check/call #8FBC8B, fold #6DA2C0,
  // bet buckets s0, s1, s3, s4, s5 (skipping s2 #CF7D65 so 33%/75% separate cleanly), all-in s6 #8F3027.
  static const std::array<Rgb, kNumPaletteKeys> warm = {hex("#6DA2C0"), hex("#8FBC8B"), hex("#8FBC8B"),
                                                        hex("#E9967A"), hex("#DD8A70"), hex("#C16D59"),
                                                        hex("#B15B4A"), hex("#9F4236"), hex("#8F3027")};
  switch (p) {
    case PalettePreset::kClassic:
      return classic;
    case PalettePreset::kColourBlind:
      return colour_blind;
    case PalettePreset::kWarm:
      return warm;
  }
  return classic;
}

int aggression_rank(gs::api::ActionKind k) {
  using gs::api::ActionKind;
  switch (k) {
    case ActionKind::kAllIn:
      return 0;
    case ActionKind::kBet:
    case ActionKind::kRaise:
      return 1;
    case ActionKind::kCheck:
    case ActionKind::kCall:
      return 2;
    case ActionKind::kFold:
      return 3;
  }
  return 2;
}
}  // namespace

std::string_view key_name(PaletteKey k) { return kKeyNames[size_t(k)]; }

std::optional<PaletteKey> key_from_name(std::string_view name) {
  for (size_t i = 0; i < kKeyNames.size(); ++i)
    if (kKeyNames[i] == name) return PaletteKey(i);
  return std::nullopt;
}

PaletteKey shade_for_pot_fraction(double f) {
  if (f <= 0.25) return PaletteKey::kBetLE25;
  if (f <= 0.50) return PaletteKey::kBetLE50;
  if (f <= 0.80) return PaletteKey::kBetLE80;
  if (f <= 1.25) return PaletteKey::kBetLE125;
  return PaletteKey::kBetOver;
}

std::vector<int> band_permutation(const gs::api::ActionVec& actions, BandOrder order) {
  std::vector<int> idx(actions.size());
  std::iota(idx.begin(), idx.end(), 0);
  if (order == BandOrder::kEngine) return idx;
  std::stable_sort(idx.begin(), idx.end(), [&](int i, int j) {
    const auto &a = actions[size_t(i)], &b = actions[size_t(j)];
    const int ra = aggression_rank(a.kind), rb = aggression_rank(b.kind);
    if (ra != rb) return ra < rb;
    return a.street_to > b.street_to;
  });
  return idx;
}

PalettePreset default_palette_preset(UiTheme theme) {
  return theme == UiTheme::kLight ? PalettePreset::kWarm : PalettePreset::kClassic;
}

HeatScale::Palette default_heat_palette(UiTheme theme) {
  return theme == UiTheme::kLight ? HeatScale::Palette::kRedGreen : HeatScale::Palette::kStandard;
}

const std::array<Rgb, 6>& warm_bet_ramp() {
  static const std::array<Rgb, 6> ramp = {hex("#E9967A"), hex("#DD8A70"), hex("#CF7D65"),
                                          hex("#C16D59"), hex("#B15B4A"), hex("#9F4236")};
  return ramp;
}

const std::array<Rgb, 9>& red_green_heat_stops() {
  static const std::array<Rgb, 9> stops = {hex("#EC2627"), hex("#F75F25"), hex("#FF8228"),
                                           hex("#FFC31D"), hex("#FFF205"), hex("#C2EC16"),
                                           hex("#68E71E"), hex("#4DCE39"), hex("#2AB44C")};
  return stops;
}

Rgb yellow_range_in_color() { return hex("#FFFF00"); }

Rgb not_in_range_color(UiTheme theme) { return theme == UiTheme::kLight ? hex("#666666") : hex("#4A4A4A"); }

Rgb not_in_range_pair_color(UiTheme theme) {
  return theme == UiTheme::kLight ? hex("#888888") : hex("#5E5E5E");
}

std::array<Rgb, 4> deck_suit_colors(bool four_colour) {
  if (four_colour) return {hex("#0BAA29"), hex("#283AC4"), hex("#8B0901"), hex("#000000")};
  return {hex("#000000"), hex("#D0312D"), hex("#D0312D"), hex("#000000")};
}

ActionPalette ActionPalette::for_theme(UiTheme theme) {
  ActionPalette p;
  p.preset = default_palette_preset(theme);
  p.heat = default_heat_palette(theme);
  return p;
}

Rgb ActionPalette::color(PaletteKey k) const {
  if (auto it = overrides.find(key_name(k)); it != overrides.end()) return it->second;
  return preset_colors(preset)[size_t(k)];
}

Rgb ActionPalette::label_ink(PaletteKey k) const { return color(k).legible_text(); }

ActionSwatch ActionPalette::swatch(PaletteKey k) const {
  const Rgb c = color(k);
  return {c, c.legible_text()};
}

PaletteKey ActionPalette::key(const gs::api::Action& a) {
  using gs::api::ActionKind;
  switch (a.kind) {
    case ActionKind::kFold:
      return PaletteKey::kFold;
    case ActionKind::kCheck:
      return PaletteKey::kCheck;
    case ActionKind::kCall:
      return PaletteKey::kCall;
    case ActionKind::kAllIn:
      return PaletteKey::kAllIn;
    case ActionKind::kBet:
    case ActionKind::kRaise:
      return shade_for_pot_fraction(a.pot_fraction);
  }
  return PaletteKey::kCheck;
}

std::vector<Rgb> ActionPalette::colors(const gs::api::ActionVec& actions) const {
  using gs::api::ActionKind;
  std::vector<PaletteKey> keys(actions.size());
  std::vector<int> warm_step(actions.size(), -1);
  for (size_t i = 0; i < actions.size(); ++i) keys[i] = key(actions[i]);
  if (shading == SizeShading::kRelative) {
    std::vector<size_t> sized;
    for (size_t i = 0; i < actions.size(); ++i)
      if (actions[i].kind == ActionKind::kBet || actions[i].kind == ActionKind::kRaise) sized.push_back(i);
    std::stable_sort(sized.begin(), sized.end(),
                     [&](size_t a, size_t b) { return actions[a].street_to < actions[b].street_to; });
    const size_t n = sized.size();
    if (preset == PalettePreset::kWarm) {
      // Decision 4 (user, 2026-12-07): spread over s0..s(max(3, n-1)) capped at s5 (1 -> s0; 2 -> s0, s3;
      // 6 -> s0..s5).
      const size_t hi = std::min<size_t>(5, std::max<size_t>(3, n > 0 ? n - 1 : 0));
      for (size_t rank = 0; rank < n; ++rank) {
        const size_t step = n == 1 ? 0 : size_t(std::lround(double(rank) * double(hi) / double(n - 1)));
        warm_step[sized[rank]] = int(std::min<size_t>(5, step));
      }
    } else {
      for (size_t rank = 0; rank < n; ++rank) {
        const size_t at =
            n == 1 ? 2 : size_t(std::lround(double(rank) * double(kRamp.size() - 1) / double(n - 1)));
        keys[sized[rank]] = kRamp[at];
      }
    }
  }
  std::vector<Rgb> out(actions.size());
  const auto& ramp = warm_bet_ramp();
  for (size_t i = 0; i < actions.size(); ++i) {
    const auto& a = actions[i];
    if (a.kind == ActionKind::kBet || a.kind == ActionKind::kRaise || a.kind == ActionKind::kAllIn) {
      const std::string exact = "bet:" + std::to_string(std::lround(a.pot_fraction * 100)) + "%";
      if (auto it = overrides.find(exact); it != overrides.end()) {
        out[i] = it->second;
        continue;
      }
    }
    if (warm_step[i] >= 0) {
      out[i] = ramp[size_t(warm_step[i])];
      continue;
    }
    out[i] = color(keys[i]);
  }
  return out;
}

std::vector<Rgb> ActionPalette::label_inks(const gs::api::ActionVec& actions) const {
  const std::vector<Rgb> cols = colors(actions);
  std::vector<Rgb> out;
  out.reserve(cols.size());
  for (const Rgb& c : cols) out.push_back(c.legible_text());
  return out;
}

std::vector<ActionSwatch> ActionPalette::swatches(const gs::api::ActionVec& actions) const {
  const std::vector<Rgb> cols = colors(actions);
  std::vector<ActionSwatch> out;
  out.reserve(cols.size());
  for (const Rgb& c : cols) out.push_back({c, c.legible_text()});
  return out;
}

HeatScale HeatScale::fitting(const std::vector<double>& values, Kind kind, double centre, Palette palette) {
  double lo = INFINITY, hi = -INFINITY;
  for (const double v : values)
    if (std::isfinite(v)) lo = std::min(lo, v), hi = std::max(hi, v);
  if (!(lo <= hi)) return {kind, centre - 1, centre + 1, centre, palette};
  if (kind == Kind::kSequential) return {kind, lo, hi > lo ? hi : lo + 1, centre, palette};
  const double r = std::max({std::fabs(hi - centre), std::fabs(lo - centre), 1e-9});
  return {kind, centre - r, centre + r, centre, palette};
}

double HeatScale::position(double v) const {
  if (!(upper > lower) || !std::isfinite(v)) return 0.5;
  return std::clamp((v - lower) / (upper - lower), 0.0, 1.0);
}

Rgb HeatScale::color(double v) const { return color_at(position(v)); }

Rgb HeatScale::color_at(double t) const {
  static const std::vector<Rgb> seq = {hex("#1B2A6B"), hex("#1F7A8C"), hex("#3FB59A"), hex("#F2D33B")};
  static const std::vector<Rgb> div = {hex("#5B2A86"), hex("#9A7CB8"), hex("#8E8E8E"), hex("#7DBE7A"),
                                       hex("#1F8A3B")};
  static const std::vector<Rgb> red_green = [] {
    const auto& stops = red_green_heat_stops();
    return std::vector<Rgb>(stops.begin(), stops.end());
  }();
  static const std::vector<Rgb> yellow_range = {hex("#999999"), hex("#B8B786"), hex("#D4D16F"),
                                                hex("#EAE853"), hex("#FFFF00")};
  const auto& s = palette == Palette::kRedGreen      ? red_green
                  : palette == Palette::kYellowRange ? yellow_range
                  : kind == Kind::kSequential        ? seq
                                                     : div;
  const double x = std::clamp(t, 0.0, 1.0) * double(s.size() - 1);
  const size_t i = std::min(size_t(x), s.size() - 2);
  return s[i].mix(s[i + 1], x - double(i));
}

}  // namespace gs::app
