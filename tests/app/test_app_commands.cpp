// C3' command catalog (gui.md §2.12): unique ids and shortcuts, platform glyphs, Slint key parts.
#include <set>
#include <string>

#include "app/commands.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_commands_unique) {
  std::set<std::string_view> ids;
  for (const auto& c : commands()) CHECK(ids.insert(c.id).second);
  const auto dups = duplicate_shortcuts();
  for (const auto& [a, b] : dups)
    gs::test::report(__FILE__, __LINE__, "duplicate shortcut: " + a + " / " + b);
  CHECK(dups.empty());
  CHECK(find_command("solver.go") != nullptr);
  CHECK(find_command("nope") == nullptr);
}

TEST(app_commands_text_and_parts) {
  const Command* go = find_command("solver.go");
  CHECK(shortcut_text(go->shortcut, Platform::kMac) == "⌘R");
  CHECK(shortcut_text(go->shortcut, Platform::kOther) == "Ctrl+R");
  const Command* ev = find_command("view.mode.ev");
  CHECK(shortcut_text(ev->shortcut, Platform::kMac) == "⌥⌘3");
  CHECK(shortcut_text(ev->shortcut, Platform::kOther) == "Ctrl+Alt+3");
  CHECK(shortcut_parts(ev->shortcut) == (std::vector<std::string>{"Alt", "Control", "Digit3"}));
  const Command* units = find_command("view.units");
  CHECK(shortcut_text(units->shortcut, Platform::kMac) == "⌃⌘U");
  CHECK(shortcut_parts(units->shortcut) == (std::vector<std::string>{"Meta", "Control", "U"}));
  const Command* root = find_command("nav.root");
  CHECK(shortcut_text(root->shortcut, Platform::kMac) == "⌥⌘↑");
  CHECK(shortcut_text(find_command("nav.up")->shortcut, Platform::kMac) == "⌫");
  CHECK(find_command("nav.up")->bare_key);
  CHECK(shortcut_parts(find_command("app.about")->shortcut).empty());
  CHECK(menu_title(MenuId::kNavigate) == "Navigate");
}

TEST(app_features_switch) {
  CHECK(feature_available(Feature::kAlways));
  // U5, U8, U9, and U10 features are enabled; later packages remain hidden until built.
  CHECK(feature_available(Feature::kSaveFull));
  CHECK(feature_available(Feature::kFavorites));
  CHECK(feature_available(Feature::kLibraryWindow));
  CHECK(feature_available(Feature::kDoubleGrid));
  CHECK(feature_available(Feature::kAdaptiveLayout));
  CHECK(feature_available(Feature::kTreeEditor));
  CHECK(feature_available(Feature::kRunouts));
  CHECK(feature_available(Feature::kLineFreqOverlay));
  for (const auto& sp : feature_specs()) {
    CHECK(!sp.id.empty() && !sp.owner.empty());
    if (sp.feature != Feature::kAlways && sp.owner != "U5" && sp.owner != "U8" && sp.owner != "U9" && sp.owner != "U10")
      CHECK(!feature_available(sp.feature));
  }
  {
    ScopedFeatureOverride ov(Feature::kNodeLocking, true);
    CHECK(feature_available(Feature::kNodeLocking));
    CHECK(!feature_available(Feature::kEqrView));
  }
  CHECK(!feature_available(Feature::kNodeLocking));
  // Double Grid (U8) is enabled; template chooser stays gated behind kTemplateChooser.
  CHECK(find_command("view.double_grid")->available());
  CHECK(!find_command("file.new_from_template")->available());
  {
    ScopedFeatureOverride ov(Feature::kDoubleGrid, false);
    CHECK(!find_command("view.double_grid")->available());
  }
  {
    ScopedFeatureOverride ov(Feature::kTemplateChooser, true);
    CHECK(find_command("file.new_from_template")->available());
  }
}
