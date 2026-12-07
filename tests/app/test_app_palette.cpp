// C3' palette (C6): colours by (kind, pot fraction), band order, heat scales.
#include "app/palette.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
api::Action act(api::ActionKind k, int64_t to, double frac) {
  api::Action a;
  a.kind = k;
  a.street_to = to;
  a.pot_fraction = frac;
  return a;
}
}  // namespace

TEST(app_palette_hex_and_contrast) {
  const Rgb c = *Rgb::from_hex("#3B78C9");
  CHECK(c.hex() == "#3B78C9");
  CHECK(Rgb::from_hex("3b78c9")->hex() == "#3B78C9");
  CHECK(!Rgb::from_hex("#12345").has_value());
  CHECK(!Rgb::from_hex("#12345G").has_value());
  CHECK_EQ(c.argb(), 0xFF3B78C9u);
  const Rgb white{1, 1, 1}, black{0, 0, 0};
  CHECK_NEAR(white.contrast(black), 21.0, 1e-9);
  CHECK(white.legible_text() == black);
}

TEST(app_palette_shades_and_keys) {
  CHECK(shade_for_pot_fraction(0.25) == PaletteKey::kBetLE25);
  CHECK(shade_for_pot_fraction(0.33) == PaletteKey::kBetLE50);
  CHECK(shade_for_pot_fraction(0.75) == PaletteKey::kBetLE80);
  CHECK(shade_for_pot_fraction(1.0) == PaletteKey::kBetLE125);
  CHECK(shade_for_pot_fraction(2.0) == PaletteKey::kBetOver);
  CHECK(key_from_name("bet.le50") == PaletteKey::kBetLE50);
  CHECK(key_name(PaletteKey::kAllIn) == "allin");
  ActionPalette p;
  const api::ActionVec acts = {act(api::ActionKind::kCheck, 0, 0), act(api::ActionKind::kBet, 18, 0.33),
                               act(api::ActionKind::kAllIn, 975, 17.7)};
  const auto cols = p.colors(acts);
  CHECK(cols[0].hex() == "#3DA35D");
  CHECK(cols[1].hex() == "#E5674A");
  CHECK(cols[2].hex() == "#4A0A12");
  p.overrides["bet:33%"] = *Rgb::from_hex("#010203");
  CHECK(p.colors(acts)[1].hex() == "#010203");
  p.overrides.clear();
  p.preset = PalettePreset::kColourBlind;
  CHECK(p.colors(acts)[0].hex() == "#009E73");
}

TEST(app_palette_relative_shading) {
  ActionPalette p;
  p.shading = SizeShading::kRelative;
  const api::ActionVec one = {act(api::ActionKind::kCheck, 0, 0), act(api::ActionKind::kBet, 18, 0.1)};
  CHECK(p.colors(one)[1] == p.color(PaletteKey::kBetLE80));  // a lone bet: the middle shade (U2-2)
  const api::ActionVec three = {act(api::ActionKind::kBet, 90, 1), act(api::ActionKind::kBet, 10, 0.1),
                                act(api::ActionKind::kBet, 40, 0.5)};
  const auto c = p.colors(three);
  CHECK(c[1] == p.color(PaletteKey::kBetLE25));
  CHECK(c[2] == p.color(PaletteKey::kBetLE80));
  CHECK(c[0] == p.color(PaletteKey::kBetOver));
}

TEST(app_palette_band_order_is_pio) {
  const api::ActionVec acts = {act(api::ActionKind::kFold, 0, 0), act(api::ActionKind::kCall, 18, 0),
                               act(api::ActionKind::kRaise, 54, 0.6), act(api::ActionKind::kRaise, 120, 1.3),
                               act(api::ActionKind::kAllIn, 975, 9)};
  CHECK(band_permutation(acts, BandOrder::kAggressiveFirst) == (std::vector<int>{4, 3, 2, 1, 0}));
  CHECK(band_permutation(acts, BandOrder::kEngine) == (std::vector<int>{0, 1, 2, 3, 4}));
}

TEST(app_palette_heat_scale) {
  const HeatScale d = HeatScale::fitting({-2, 1, 4}, HeatScale::Kind::kDiverging, 1);
  CHECK_NEAR(d.lower, -2, 1e-12);
  CHECK_NEAR(d.upper, 4, 1e-12);
  CHECK_NEAR(d.position(1), 0.5, 1e-12);
  CHECK(d.color(1).hex() == "#8E8E8E");  // the centre is grey
  const HeatScale s = HeatScale::fitting({}, HeatScale::Kind::kSequential);
  CHECK(s.upper > s.lower);
  CHECK(s.color_at(0).hex() == "#1B2A6B");
  CHECK(s.color_at(1).hex() == "#F2D33B");
  // Red–green EV/Equity 9-stop ramp (docs/design/ux_tokens.md §2.5).
  const HeatScale rg{HeatScale::Kind::kSequential, 0, 100, 0, HeatScale::Palette::kRedGreen};
  const char* const want_stops[9] = {"#EC2627", "#F75F25", "#FF8228", "#FFC31D", "#FFF205",
                                     "#C2EC16", "#68E71E", "#4DCE39", "#2AB44C"};
  for (int i = 0; i < 9; ++i) CHECK(rg.color_at(double(i) / 8.0).hex() == want_stops[i]);
  // Yellow range ramp: grey -> #FFFF00.
  const HeatScale pr{HeatScale::Kind::kSequential, 0, 1, 0, HeatScale::Palette::kYellowRange};
  CHECK(pr.color_at(0).hex() == "#999999");
  CHECK(pr.color_at(1).hex() == "#FFFF00");
  CHECK(yellow_range_in_color().hex() == "#FFFF00");
}

TEST(app_palette_warm_preset_and_label_ink) {
  // Recommended for the light theme: Warm + Red–green; dark keeps Classic + Standard.
  CHECK(default_palette_preset(UiTheme::kLight) == PalettePreset::kWarm);
  CHECK(default_heat_palette(UiTheme::kLight) == HeatScale::Palette::kRedGreen);
  CHECK(default_palette_preset(UiTheme::kDark) == PalettePreset::kClassic);
  CHECK(default_heat_palette(UiTheme::kDark) == HeatScale::Palette::kStandard);

  ActionPalette p = ActionPalette::for_theme(UiTheme::kLight);
  CHECK(p.preset == PalettePreset::kWarm);
  CHECK(p.heat == HeatScale::Palette::kRedGreen);

  // Approved Warm preset colours and per-action label ink (user decision 10, 2026-12-07).
  struct Case {
    PaletteKey key;
    const char* fill;
    const char* ink;
  };
  const Case cases[kNumPaletteKeys] = {
      {PaletteKey::kFold, "#6DA2C0", "#000000"},     {PaletteKey::kCheck, "#8FBC8B", "#000000"},
      {PaletteKey::kCall, "#8FBC8B", "#000000"},     {PaletteKey::kBetLE25, "#E9967A", "#000000"},
      {PaletteKey::kBetLE50, "#DD8A70", "#000000"},  {PaletteKey::kBetLE80, "#C16D59", "#000000"},
      {PaletteKey::kBetLE125, "#B15B4A", "#FFFFFF"}, {PaletteKey::kBetOver, "#9F4236", "#FFFFFF"},
      {PaletteKey::kAllIn, "#8F3027", "#FFFFFF"},
  };
  for (const auto& c : cases) {
    CHECK(p.color(c.key).hex() == c.fill);
    CHECK(p.label_ink(c.key).hex() == c.ink);
    const ActionSwatch sw = p.swatch(c.key);
    CHECK(sw.fill.hex() == c.fill);
    CHECK(sw.ink.hex() == c.ink);
  }
  // Full 6-step Warm bet ramp (including s2 #CF7D65): s0..s3 -> black, s4..s5 -> white.
  const auto& ramp = warm_bet_ramp();
  CHECK(ramp[2].hex() == "#CF7D65");
  CHECK(ramp[2].legible_text().hex() == "#000000");

  // Not-in-range and suit tokens.
  CHECK(not_in_range_color(UiTheme::kLight).hex() == "#666666");
  CHECK(not_in_range_pair_color(UiTheme::kLight).hex() == "#888888");
  CHECK(not_in_range_color(UiTheme::kDark).hex() == "#4A4A4A");
  CHECK(not_in_range_pair_color(UiTheme::kDark).hex() == "#5E5E5E");
  const auto suits = deck_suit_colors(true);
  CHECK(suits[0].hex() == "#0BAA29");  // clubs
  CHECK(suits[1].hex() == "#283AC4");  // diamonds
  CHECK(suits[2].hex() == "#8B0901");  // hearts
  CHECK(suits[3].hex() == "#000000");  // spades
  const auto two_colour = deck_suit_colors(false);
  CHECK(two_colour[0].hex() == "#000000" && two_colour[3].hex() == "#000000");
  CHECK(two_colour[1].hex() == "#D0312D" && two_colour[2].hex() == "#D0312D");

  // ActionVec swatches & dynamic ink recomputation on key and per-size overrides.
  const api::ActionVec acts = {
      act(api::ActionKind::kFold, 0, 0),     act(api::ActionKind::kCall, 10, 0),
      act(api::ActionKind::kBet, 15, 0.25),  act(api::ActionKind::kBet, 25, 0.50),
      act(api::ActionKind::kBet, 40, 0.75),  act(api::ActionKind::kBet, 60, 1.00),
      act(api::ActionKind::kBet, 100, 1.50), act(api::ActionKind::kAllIn, 500, 5.0),
  };
  const auto sws = p.swatches(acts);
  CHECK_EQ(sws.size(), acts.size());
  CHECK(sws[0].ink.hex() == "#000000");
  CHECK(sws[4].fill.hex() == "#C16D59" && sws[4].ink.hex() == "#000000");
  CHECK(sws[5].fill.hex() == "#B15B4A" && sws[5].ink.hex() == "#FFFFFF");
  CHECK(sws[6].fill.hex() == "#9F4236" && sws[6].ink.hex() == "#FFFFFF");
  CHECK(sws[7].fill.hex() == "#8F3027" && sws[7].ink.hex() == "#FFFFFF");

  // Key override: dark fold flips ink to white; light all-in flips ink to black.
  p.overrides["fold"] = *Rgb::from_hex("#101010");
  p.overrides["allin"] = *Rgb::from_hex("#FFFF00");
  CHECK(p.label_ink(PaletteKey::kFold).hex() == "#FFFFFF");
  CHECK(p.label_ink(PaletteKey::kAllIn).hex() == "#000000");
  // Exact-size override recomputes ink too.
  p.overrides["bet:75%"] = *Rgb::from_hex("#220000");
  const auto inks = p.label_inks(acts);
  CHECK(inks[0].hex() == "#FFFFFF");  // overridden fold
  CHECK(inks[4].hex() == "#FFFFFF");  // overridden bet:75%
  CHECK(inks[7].hex() == "#000000");  // overridden allin

  // Warm relative shading (decision 4): 1 -> s0; 2 -> s0, s3; 6 -> s0..s5.
  ActionPalette rel = ActionPalette::for_theme(UiTheme::kLight);
  rel.shading = SizeShading::kRelative;
  const api::ActionVec one = {act(api::ActionKind::kCheck, 0, 0), act(api::ActionKind::kBet, 50, 0.5)};
  CHECK(rel.colors(one)[1].hex() == "#E9967A");
  const api::ActionVec two = {act(api::ActionKind::kBet, 72, 0.4), act(api::ActionKind::kBet, 121, 0.67)};
  CHECK(rel.colors(two)[0].hex() == "#E9967A");
  CHECK(rel.colors(two)[1].hex() == "#C16D59");
  const api::ActionVec six = {act(api::ActionKind::kBet, 11, 0.1), act(api::ActionKind::kBet, 18, 0.2),
                              act(api::ActionKind::kBet, 28, 0.3), act(api::ActionKind::kBet, 47, 0.5),
                              act(api::ActionKind::kBet, 85, 0.9), act(api::ActionKind::kBet, 180, 1.8)};
  const auto six_cols = rel.colors(six);
  for (size_t i = 0; i < 6; ++i) CHECK(six_cols[i] == ramp[i]);
  rel.overrides["bet:30%"] = *Rgb::from_hex("#123456");
  CHECK(rel.colors(six)[2].hex() == "#123456");
  CHECK(rel.label_inks(six)[2].hex() == "#FFFFFF");
}
