// C3' app core: application settings (gui.md §2.13 "Settings", grouped as Pio does: Appearance, Data
// presentation, Solver, Files, Shortcuts). Persisted as JSON in settings_file() (paths.hpp); unknown keys
// are ignored and missing keys keep their defaults, so files from older or newer versions load.
// The UI keeps one Settings value and pushes a changed one to every open window (SettingsStore).
//
// Schema versioning: the file says "schema": "isolver.settings/<N>". kSettingsVersion is the version this
// build writes. Older files are migrated step by step on load (migrate_settings_json); a newer file loads
// leniently (known keys only), and SettingsStore keeps its unknown keys when it saves, so running an older
// build does not wipe a newer build's settings.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/browser_layout.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/node_path.hpp"  // NodeIdForm
#include "app/palette.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// 1: S0; 2: S1 (deck, heat palette, Files ▸ save / autosave); 3: L1 (the theme is stored only once chosen);
// 4: L2 (the data-colour defaults flip to Warm, Red–green and the four-colour deck; migrate_settings_json);
// 5: U7 (data.explorer: the Range Explorer's bucket groups, custom groups, full bars and c / %; data.graph: the
// graph's show boxes; new keys only, so 4 -> 5 keeps every value);
// 6: U8 (appearance.browser_layout: "auto" | "large" | "small") + U15 (appearance.cell_fill,
// appearance.normalize_weights, data.frequency_mode, data.line_memory, data.auto_refresh_values,
// data.bucket_edges); new keys only, so 5 -> 6 keeps every value.
inline constexpr int kSettingsVersion = 6;

// The theme of a user who has not picked one: Light (the approved token sheet's default) since the L2 + L4
// integration, when the last screen moved onto the design tokens (Dark from L1 until then, while tab contents
// still drew dark). The flip needs no new schema step: since schema 3 the theme is stored only once picked
// (the 2 -> 3 step drops the value v2 builds wrote on every save), so a stored "light" or "dark" is the user's
// choice and stays, and everyone who never chose gets the new default.
inline constexpr UiTheme kDefaultUiTheme = UiTheme::kLight;

struct Settings {
  struct Appearance {
    // UX-2a: "light" or "dark", set (and stored) only when the user picks one (Settings ▸ Appearance ▸ Theme,
    // Linux Settings ▸ Theme); unset means kDefaultUiTheme. Read it through ui_theme().
    std::optional<UiTheme> theme;
    UiTheme ui_theme() const { return theme.value_or(kDefaultUiTheme); }
    // v6 (U8): Auto / Large / Small browser layout (Settings ▸ Appearance ▸ Browser layout; View ▸ Layout).
    BrowserLayoutMode browser_layout = BrowserLayoutMode::kAuto;
    // Warm since L2 (ux_tokens.md decision 1, "Defaults until the layout packages"); Classic before.
    PalettePreset palette = PalettePreset::kWarm;
    SizeShading shading = SizeShading::kAbsolute;
    BandOrder band_order = BandOrder::kAggressiveFirst;
    bool fill_by_weight = true;                                 // legacy toggle ("fill height" vs full cell)
    // v6 (U15): generalized cell fill mode & weight normalization.
    CellFill cell_fill = CellFill::kRangeHeight;
    bool normalize_weights = false;
    std::map<std::string, Rgb, std::less<>> palette_overrides;  // key name or "bet:75%" -> colour
    // v2
    // Value heat maps (C6 §3): "standard" or "red-green" (read: also "pio", the S2 name). Red–green since L2
    // (decision 5); with it the Range view uses the yellow range scale (decision 6).
    HeatScale::Palette heat_palette = HeatScale::Palette::kRedGreen;
    // Cards (gui.md §2.13 "States"): the four-colour deck since L2 (decision 12).
    bool four_colour_deck = true;
    bool action_numbers = true;  // per-action numbers in wide cells (C6 §5)
    bool operator==(const Appearance&) const = default;
  } appearance;
  struct Data {
    Units units = Units::kChips;
    NodeIdForm node_id = NodeIdForm::kPio;
    bool refresh_on_hover = true;  // false = refresh on click
    bool show_folded_hands = false;
    // v5 (U7): Settings ▸ Data presentation ▸ Range Explorer and the graph's boxes.
    ExplorerSettings explorer;
    GraphSettings graph;
    // v6 (U15): real frequency, line memory (D15), auto-refresh while solving, and size bucket edges.
    FrequencyMode frequency_mode = FrequencyMode::kCombo;
    bool line_memory = true;
    bool auto_refresh_values = true;
    std::vector<double> bucket_edges = default_bucket_edges();
    bool operator==(const Data&) const = default;
  } data;
  struct Solver {
    std::string backend = "hybrid";  // HU engine_json "backend"; "cpu" where Metal / CUDA is missing
    gs::api::Performance perf = gs::api::Performance::kBalanced;
    int32_t threads = 0;        // 0 = profile default
    double accuracy_pct = 0.3;  // stop target, % of the starting pot
    uint32_t max_iterations = 1000;
    bool isomorphism = true;
    double memory_warning = 0.70;  // fraction of available RAM (gui.md §3.7)
    bool operator==(const Solver&) const = default;
  } solver;
  struct Files {
    std::string library_root;  // empty = default_library_root()
    // v2
    gs::api::SaveMode default_save_mode = gs::api::SaveMode::kStandard;  // v0.1: Standard only
    bool autosave_documents = true;     // crash-recovery copies of edited .ispot documents
    int32_t autosave_interval_s = 30;   // >= 5
    bool autosave_solution = false;     // save a finished solve to Library/Solutions (D25: off, Pio-like)
    bool reopen_documents = true;       // reopen the documents open at quit (session restore)
    // UA3: a launch with nothing to reopen shows File ▸ New's game chooser over its untitled window (the kind used
    // last preselected, stored with the window state: UiStateStore::last_new_game); off: that kind opens directly.
    bool show_game_chooser = true;
    bool operator==(const Files&) const = default;
  } files;
  struct Shortcuts {
    bool vertical_browsing_ctrl = false;  // ⌃ instead of ⌘ for vertical browsing (D9)
    bool number_keys_take_actions = true;
    bool operator==(const Shortcuts&) const = default;
  } shortcuts;
  bool operator==(const Settings&) const = default;

  std::string to_json() const;
  // Lenient: malformed values keep their defaults; `error` (if given) receives a message on a parse failure.
  static Settings from_json(const std::string& text, std::string* error = nullptr);
  struct LoadInfo {
    int version = 0;       // the file's schema version (0: none / not a settings file)
    bool migrated = false;  // an older version was migrated
    bool newer = false;     // written by a newer build: unknown keys were ignored
  };
  static Settings from_json(const std::string& text, std::string* error, LoadInfo* info);

  ActionPalette action_palette() const;
  gs::api::EngineOptions engine_options() const;  // engine_json = {"backend":..., "isomorphism":...}
  gs::api::Targets targets() const;
  std::filesystem::path library_root_path() const;  // files.library_root or default_library_root()
};

// The settings document's version: "isolver.settings/2" -> 2; 1 when the key is missing (S0 wrote
// "isolver.settings/1"); 0 when unparseable.
int settings_schema_version(const std::string& schema);
// Rewrites an older settings JSON text to kSettingsVersion (one step per version); a newer or current text
// comes back unchanged. Exposed for tests.
std::string migrate_settings_json(const std::string& text);

// Load / save with an atomic replace (temporary file + rename). A missing file yields the defaults.
Settings load_settings(const std::filesystem::path& file, std::string* error = nullptr);
bool save_settings(const Settings& s, const std::filesystem::path& file, std::string* error = nullptr);

// The app's one Settings value (gui.md §3.5 "Preferences"; U1-8: open windows follow every change and only
// a change). UI thread only.
class SettingsStore {
 public:
  explicit SettingsStore(std::filesystem::path file);  // usually settings_file()
  const Settings& current() const { return current_; }
  const Settings::LoadInfo& load_info() const { return info_; }
  const std::filesystem::path& file() const { return file_; }

  bool load(std::string* error = nullptr);  // missing file = defaults; notifies when the value changed
  bool save(std::string* error = nullptr);  // keeps keys this build does not know (newer files)
  // Replaces the settings; when they differ: notifies the listeners (old, new) and saves if auto_save.
  void update(const Settings& s);
  bool auto_save = true;
  const std::string& last_error() const { return error_; }

  using Listener = std::function<void(const Settings& before, const Settings& now)>;
  int subscribe(Listener l);  // returns a token
  void unsubscribe(int token);

 private:
  void notify(const Settings& before);
  std::filesystem::path file_;
  Settings current_;
  Settings::LoadInfo info_;
  std::string raw_;  // the loaded file's text (unknown keys survive a save)
  std::string error_;
  std::vector<std::pair<int, Listener>> listeners_;
  int next_token_ = 1;
};

}  // namespace gs::app
