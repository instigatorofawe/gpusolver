// C3' app core: application settings (gui.md §2.13 "Settings", grouped as Pio does: Appearance, Data
// presentation, Solver, Files, Shortcuts). Persisted as JSON in settings_file() (paths.hpp); unknown keys
// are ignored and missing keys keep their defaults, so files from older or newer versions load.
// The UI keeps one Settings value and pushes a changed one to every open window.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

#include "app/format.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class NodeIdForm : uint8_t { kPio, kCanonical };

struct Settings {
  struct Appearance {
    PalettePreset palette = PalettePreset::kClassic;
    SizeShading shading = SizeShading::kAbsolute;
    BandOrder band_order = BandOrder::kAggressiveFirst;
    bool fill_by_weight = true;                                 // v0.1 "fill height"; false = Pio's full cell
    std::map<std::string, Rgb, std::less<>> palette_overrides;  // key name or "bet:75%" -> colour
    bool operator==(const Appearance&) const = default;
  } appearance;
  struct Data {
    Units units = Units::kChips;
    NodeIdForm node_id = NodeIdForm::kPio;
    bool refresh_on_hover = true;  // false = Pio's "refresh on click"
    bool show_folded_hands = false;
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

  ActionPalette action_palette() const;
  gs::api::EngineOptions engine_options() const;  // engine_json = {"backend":..., "isomorphism":...}
  gs::api::Targets targets() const;
};

// Load / save with an atomic replace (temporary file + rename). A missing file yields the defaults.
Settings load_settings(const std::filesystem::path& file, std::string* error = nullptr);
bool save_settings(const Settings& s, const std::filesystem::path& file, std::string* error = nullptr);

}  // namespace gs::app
