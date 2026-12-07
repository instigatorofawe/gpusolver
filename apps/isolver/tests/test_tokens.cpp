// Headless runtime verification of the UX-2a Slint design tokens (CTest isolver_token_tests).
// Exercises ThemeState light/dark switching, Palette.color-scheme sync through ThemeSync, DataColors
// per-action WCAG label ink, and offscreen rendering of every Layer 3 text and control component without a
// window system.
#include <slint-platform.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "app/palette.hpp"
#include "token_check.h"

namespace {

class HeadlessWindow : public slint::platform::WindowAdapter {
 public:
  slint::platform::SoftwareRenderer renderer_{
      slint::platform::SoftwareRenderer::RepaintBufferType::NewBuffer};
  slint::PhysicalSize size_{slint::Size<uint32_t>{480, 360}};
  slint::PhysicalSize size() override { return size_; }
  void set_size(slint::PhysicalSize s) override {
    size_ = s;
    window().dispatch_resize_event(slint::LogicalSize(slint::Size<float>{float(s.width), float(s.height)}));
  }
  slint::platform::AbstractRenderer& renderer() override { return renderer_; }
  void set_visible(bool v) override {
    if (v)
      window().dispatch_resize_event(
          slint::LogicalSize(slint::Size<float>{float(size_.width), float(size_.height)}));
  }
};

class HeadlessPlatform : public slint::platform::Platform {
 public:
  std::vector<HeadlessWindow*> windows;
  std::unique_ptr<slint::platform::WindowAdapter> create_window_adapter() override {
    auto w = std::make_unique<HeadlessWindow>();
    windows.push_back(w.get());
    return w;
  }
};

std::string hex(slint::Color c) {
  char buf[8];
  std::snprintf(buf, sizeof buf, "#%02X%02X%02X", unsigned(c.red()), unsigned(c.green()), unsigned(c.blue()));
  return buf;
}

slint::Color to_slint(gs::app::Rgb c) { return slint::Color::from_argb_encoded(c.argb()); }

int failures = 0;
void check(bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

void render_once(HeadlessWindow& hw) {
  slint::platform::update_timers_and_animations();
  std::vector<slint::Rgb8Pixel> fb(size_t(hw.size_.width) * size_t(hw.size_.height));
  hw.renderer_.render(fb, hw.size_.width);
}

}  // namespace

int main() {
  auto plat = std::make_unique<HeadlessPlatform>();
  HeadlessPlatform* raw_plat = plat.get();
  slint::platform::set_platform(std::move(plat));

  auto win = TokenCheckWindow::create();
  win->show();
  check(!raw_plat->windows.empty(), "window adapter created");
  HeadlessWindow& hw = *raw_plat->windows.front();
  render_once(hw);

  // 1. Default theme is Light.
  auto& ts = win->global<ThemeState>();
  check(ts.get_id() == ThemeId::Light, "default ThemeState.id is light");
  check(!ts.get_dark(), "default ThemeState.dark is false");
  check(hex(win->get_surface_base()) == "#F0F0F0", "light Surface.base is #F0F0F0");
  check(hex(win->get_surface_raised()) == "#FFFFFF", "light Surface.raised is #FFFFFF");
  check(hex(win->get_surface_sunken()) == "#FFFFFF", "light Surface.sunken is #FFFFFF");
  check(hex(win->get_surface_control()) == "#E1E1E1", "light Surface.control is #E1E1E1");
  check(hex(win->get_ink_primary()) == "#000000", "light Ink.primary is #000000");
  check(hex(win->get_ink_muted()) == "#6D6D6D", "light Ink.muted is #6D6D6D");
  check(hex(win->get_grid_nir()) == "#666666", "light GridColors.nir is #666666");
  check(hex(win->get_grid_nir_pair()) == "#888888", "light GridColors.nir-pair is #888888");
  // ColorScheme is a std-widgets enum Slint 1.19 only exposes to C++ under cbindgen_private (internal API;
  // revisit if a Slint update moves it).
  check(win->get_palette_scheme() == slint::cbindgen_private::ColorScheme::Light,
        "initial Palette.color-scheme is Light (ThemeSync init)");
  // Text styles carry the approved line heights as their min-height.
  check(win->get_caption_line() == 13.f, "Caption line height is 13px");
  check(win->get_display_line() == 30.f, "Display line height is 30px");

  // 2. DataColors defaults + per-action label ink.
  check(hex(win->get_fold_fill()) == "#6DA2C0", "DataColors.fold.fill is #6DA2C0");
  check(hex(win->get_fold_ink()) == "#000000", "DataColors.fold.ink is #000000");
  check(hex(win->get_allin_fill()) == "#8F3027", "DataColors.allin.fill is #8F3027");
  check(hex(win->get_allin_ink()) == "#FFFFFF", "DataColors.allin.ink is #FFFFFF");
  check(hex(win->get_bet_le125_fill()) == "#B15B4A", "DataColors.bet-le125.fill is #B15B4A");
  check(hex(win->get_bet_le125_ink()) == "#FFFFFF", "DataColors.bet-le125.ink is #FFFFFF");

  // 3. Runtime switch to Dark theme re-evaluates semantic tokens and Palette.color-scheme.
  ts.set_id(ThemeId::Dark);
  render_once(hw);
  check(ts.get_dark(), "switched ThemeState.dark is true");
  check(hex(win->get_surface_base()) == "#1E1E1E", "dark Surface.base is #1E1E1E");
  check(hex(win->get_surface_raised()) == "#262626", "dark Surface.raised is #262626");
  check(hex(win->get_surface_sunken()) == "#171717", "dark Surface.sunken is #171717");
  check(hex(win->get_surface_control()) == "#303030", "dark Surface.control is #303030");
  check(hex(win->get_ink_primary()) == "#E6E6E6", "dark Ink.primary is #E6E6E6");
  check(hex(win->get_ink_muted()) == "#9A9A9A", "dark Ink.muted is #9A9A9A");
  check(hex(win->get_grid_nir()) == "#4A4A4A", "dark GridColors.nir is #4A4A4A");
  check(hex(win->get_grid_nir_pair()) == "#5E5E5E", "dark GridColors.nir-pair is #5E5E5E");
  check(win->get_palette_scheme() == slint::cbindgen_private::ColorScheme::Dark,
        "Palette.color-scheme switched to Dark (ThemeSync changed)");

  // 4. Pushing an overridden C++ ActionPalette updates DataColors fill and recomputed WCAG ink.
  auto pal = gs::app::ActionPalette::for_theme(gs::app::UiTheme::kLight);
  pal.overrides["fold"] = *gs::app::Rgb::from_hex("#101010");
  const auto fold_sw = pal.swatch(gs::app::PaletteKey::kFold);
  win->global<DataColors>().set_fold(ActionColor{to_slint(fold_sw.fill), to_slint(fold_sw.ink)});
  render_once(hw);
  check(hex(win->get_fold_fill()) == "#101010", "overridden DataColors.fold.fill is #101010");
  check(hex(win->get_fold_ink()) == "#FFFFFF", "overridden DataColors.fold.ink recomputed to #FFFFFF");

  // 5. Switch back to Light.
  ts.set_id(ThemeId::Light);
  render_once(hw);
  check(hex(win->get_surface_base()) == "#F0F0F0", "restored Surface.base is #F0F0F0");
  check(win->get_palette_scheme() == slint::cbindgen_private::ColorScheme::Light,
        "Palette.color-scheme restored to Light");

  if (failures == 0) std::printf("isolver_token_tests: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
