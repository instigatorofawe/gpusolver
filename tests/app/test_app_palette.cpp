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
}
