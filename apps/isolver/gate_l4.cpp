// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// L4: the app windows and dialogs in both themes, the new Settings controls (gate_l4.cpp).
void Gate::steps_l4() {
  // ---- L4 (ui_layout_plan.md §3.7): the app windows and dialogs in both themes -----------------------------
  // Settings (each tab), About, Keyboard Shortcuts, What the Numbers Mean and the confirmation dialog, each
  // switched to Light and to Dark on its own window (globals are per window; the stored setting is not
  // touched), with a screenshot of each: l4_<screen>_{light,dark}.png. Then the new Settings controls.
  {
    auto theme_of = [](auto& handle, bool dark) {
      handle->template global<ThemeState>().set_id(dark ? ThemeId::Dark : ThemeId::Light);
    };
    const char* const tabs[] = {"appearance", "data", "solver", "files", "shortcuts"};
    for (int t = 0; t < 5; ++t)
      l4_screens.push_back({std::string("settings_") + tabs[t],
                            [this, t, theme_of](bool dark) {
                              app.show_settings(t);
                              auto* s = app.settings_window();
                              if (!s) return false;
                              (*s)->set_select_tab(t);
                              theme_of(*s, dark);
                              return true;
                            },
                            [this]() -> const slint::Window* {
                              auto* s = app.settings_window();
                              return s ? &(*s)->window() : nullptr;
                            },
                            [this] {
                              if (auto* s = app.settings_window()) (*s)->hide();
                            }});
    l4_screens.push_back({"about",
                          [this, theme_of](bool dark) {
                            app.show_about();
                            auto* a = app.about_window();
                            if (!a) return false;
                            theme_of(*a, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* a = app.about_window();
                            return a ? &(*a)->window() : nullptr;
                          },
                          [this] {
                            if (auto* a = app.about_window()) (*a)->hide();
                          }});
    l4_screens.push_back({"shortcuts",
                          [this, theme_of](bool dark) {
                            app.show_shortcuts();
                            auto* w = app.shortcuts_window();
                            if (!w) return false;
                            theme_of(*w, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* w = app.shortcuts_window();
                            return w ? &(*w)->window() : nullptr;
                          },
                          [this] {
                            if (auto* w = app.shortcuts_window()) (*w)->hide();
                          }});
    l4_screens.push_back({"numbers",
                          [this, theme_of](bool dark) {
                            app.show_numbers();
                            auto* w = app.numbers_window();
                            if (!w) return false;
                            theme_of(*w, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* w = app.numbers_window();
                            return w ? &(*w)->window() : nullptr;
                          },
                          [this] {
                            if (auto* w = app.numbers_window()) (*w)->hide();
                          }});
    l4_screens.push_back({"confirm",
                          [this, theme_of](bool dark) {
                            if (!app.confirm_dialog() || !(*app.confirm_dialog())->window().is_visible()) {
                              ConfirmSpec spec;
                              spec.message = "Do you want to save the changes to “gate”?";
                              spec.detail = "Your changes are lost if you don't save them.";
                              app.confirm(spec, [](DialogChoice) {});
                            }
                            auto* c = app.confirm_dialog();
                            if (!c) return false;
                            theme_of(*c, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* c = app.confirm_dialog();
                            return c ? &(*c)->window() : nullptr;
                          },
                          [this] { app.answer_confirm(DialogChoice::kCancel); }});
  }
  for (const bool dark : {false, true}) {
    for (size_t i = 0; i < l4_screens.size(); ++i) {
      const std::string stem = "l4_" + l4_screens[i].name + (dark ? "_dark" : "_light");
      add("l4-open-" + stem, [this, i, dark] { return l4_screens[i].open(dark); });
      add("l4-shot-" + stem, [this, i, stem] {
        if (waited < 2) return false;  // the std widgets' colour animations after the theme switch settle
        const slint::Window* w = l4_screens[i].window();
        if (w && w->is_visible() && shot(*w, stem + ".png"))
          l4_shots.push_back(stem);
        else
          l4_missing.push_back(stem);
        l4_screens[i].close();
        return true;
      });
    }
  }
  add("l4-dialog-themes", [this] {
    std::string shots;
    for (const auto& s : l4_shots) shots += (shots.empty() ? "" : ", ") + s;
    std::string missing;
    for (const auto& s : l4_missing) missing += (missing.empty() ? "" : ", ") + s;
    record("l4-dialog-themes", l4_missing.empty() && l4_shots.size() == 2 * l4_screens.size(),
           std::to_string(l4_shots.size()) + " screenshots in light and dark (" + shots + ")" +
               (missing.empty() ? std::string() : "; NOT taken: " + missing));
    app.set_settings(app.settings());  // every window back on the stored theme
    app.show_settings(0);
    return true;
  });
  // Settings controls (Appearance: Browser layout, EV/equity/range maps, Cards; unbuilt Vertical browsing hidden).
  add("l4-settings-controls", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    if (waited < 2) return false;
    const gs::app::Settings before = app.settings();
    auto& w = **s;
    const bool layout_shown = w.get_show_layout_setting();
    const bool vertical_hidden = !w.get_show_vertical_browsing_setting();
    const auto names = w.get_save_mode_names();
    const bool modes = names->row_count() == 2 && std::string(*names->row_data(0)) == "Standard" &&
                       std::string(*names->row_data(1)) == "Full";
    w.set_layout_index(2);  // Small
    w.set_heat_index(1);
    w.set_deck_index(before.appearance.four_colour_deck ? 0 : 1);
    w.set_save_mode_index(1);
    w.invoke_apply();
    const auto saved = gs::app::load_settings(app.model().paths().settings_file);
    const bool layout_saved =
        app.settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall &&
        saved.appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall;
    const bool heat = app.settings().appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen &&
                      saved.appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen;
    const bool deck = app.settings().appearance.four_colour_deck != before.appearance.four_colour_deck &&
                      saved.appearance.four_colour_deck != before.appearance.four_colour_deck;
    const bool save_mode = app.settings().files.default_save_mode == gs::api::SaveMode::kFull &&
                           saved.files.default_save_mode == gs::api::SaveMode::kFull;
    record("l4-settings-controls", layout_shown && layout_saved && vertical_hidden && modes && heat && deck && save_mode,
           std::string("Appearance: browser layout ") + (layout_shown ? "shown" : "HIDDEN") +
               (layout_saved ? " (Small stored)" : " (NOT stored)") +
               "; Shortcuts: vertical browsing " + (vertical_hidden ? "hidden" : "SHOWN") +
               "; EV, equity and range maps -> Red–green " + (heat ? "stored" : "NOT stored") + "; Cards -> " +
               (deck ? "the other deck, stored" : "NOT stored") + "; Files: " +
               std::to_string(names->row_count()) + " available save modes (" +
               (modes && save_mode ? "Standard, Full; default Full stored" : "WRONG modes") + ")");
    app.set_settings(before);
    w.hide();
    return true;
  });

}
const GateStepRegistration kGateSteps_l4(200, "l4", [](const GateHooks& h) { h.gate->steps_l4(); });

}  // namespace isolver::gate_core
