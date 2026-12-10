// C3' app core: UI state that outlives a window (gui.md §2.12 "State restoration": tab, view mode, node
// path and panels per window; splitter positions across launches, Pio 3.12 [Pio S12]). The SwiftUI app
// used @SceneStorage and NSSplitView autosave; Slint has neither, so the app keeps this file:
// settings_dir() / "state.json". UI thread only.
//
//  * window frames per window kind ("spot", "shortcuts", "settings"), restored and fitted onto the screens;
//  * splitter fractions by name ("browser.main", ...);
//  * per document (.ispot / .isol path): last node and ViewState, so reopening restores the last node. An
//    .ispot also stores them in its own `ui` block; a .isol is read-only, so this is its only record;
//  * the documents open at quit (session restore);
//  * UA3: Files ▸ the game File ▸ New used last ("files": {"last_new_game": ...}; game_chooser.hpp reads it).
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gs::app {

struct WindowFrame {
  int32_t x = 0, y = 0;            // logical pixels, top-left of the window's client area
  int32_t width = 0, height = 0;   // 0 = unknown
  bool maximized = false, full_screen = false;
  bool valid() const { return width > 0 && height > 0; }
  bool operator==(const WindowFrame&) const = default;
};

struct ScreenRect {  // a screen's usable area (logical pixels)
  int32_t x = 0, y = 0, width = 0, height = 0;
};

// `f` moved (and shrunk if needed) so that it lies on the screen it overlaps most, or on the first screen
// when it overlaps none (a monitor was unplugged). An invalid `f` gives `fallback` centred on screen 0.
WindowFrame fit_to_screens(const WindowFrame& f, const std::vector<ScreenRect>& screens, const WindowFrame& fallback);
// The frame of the n-th additional window: offset down and right by 24 px per step (macOS cascading).
WindowFrame cascade(const WindowFrame& f, int n);

struct DocumentUiState {
  std::string last_path;  // canonical node path
  std::string view;       // ViewState query string
  int64_t at = 0;         // seconds since the epoch (the oldest entries go first beyond the cap)
  std::string panels;     // Large layout Workspace::Panels (Workspace::encode_panels), "" = never recorded
  // U8: per-layout panel visibility and tabs (default-initialized so existing aggregate initializers remain valid).
  std::string small_panels;  // Small layout Workspace::Panels, "" = never recorded
  int small_tab = 0;         // Small layout main tab: 0 = Grid, 1 = Explorer
  int large_dock_tab = 0;    // Large layout right-column tab: 0 = Range Explorer, 1 = Combos
  int small_dock_tab = 0;    // Small layout explorer-pane tab: 0 = Range Explorer, 1 = Combos
  bool operator==(const DocumentUiState&) const = default;
};

class UiStateStore {
 public:
  explicit UiStateStore(std::filesystem::path file = {});

  std::optional<WindowFrame> frame(const std::string& kind) const;
  void set_frame(const std::string& kind, const WindowFrame& f);

  double split(const std::string& name, double fallback) const;  // 0..1
  void set_split(const std::string& name, double fraction);

  std::optional<DocumentUiState> document(const std::filesystem::path& p) const;
  void set_document(const std::filesystem::path& p, DocumentUiState s);  // s.at = 0: now
  static constexpr size_t kMaxDocuments = 200;

  const std::vector<std::filesystem::path>& open_documents() const { return open_; }
  void set_open_documents(std::vector<std::filesystem::path> docs) { open_ = std::move(docs); }

  // UA3: the key of the game used last ("" = none); gs::app::last_game / set_last_game give it a type.
  const std::string& last_new_game() const { return last_new_game_; }
  void set_last_new_game(std::string key) {
    if (key == last_new_game_) return;
    last_new_game_ = std::move(key);
    dirty_ = true;
  }

  bool load(std::string* error = nullptr);  // missing file = empty state
  bool save(std::string* error = nullptr) const;
  bool dirty() const { return dirty_; }

 private:
  std::filesystem::path file_;
  std::map<std::string, WindowFrame> frames_;
  std::map<std::string, double> splits_;
  std::map<std::string, DocumentUiState> docs_;
  std::vector<std::filesystem::path> open_;
  std::string last_new_game_;
  mutable bool dirty_ = false;
};

}  // namespace gs::app
