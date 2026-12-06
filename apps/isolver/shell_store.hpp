// Shell-side persistence (no Slint): spot documents (.ispot, gs.spotdoc/1), the bundled templates, the
// recent-files list and the per-document window state (gui.md §2.12 "State restoration", §3.8).
// Everything is plain JSON under the app's config directory (gs::app::settings_dir() unless overridden by
// --config-dir, which the gate and smoke runs use so they never touch the user's files).
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "app/settings.hpp"
#include "gpusolver/api/types.hpp"

namespace isolver {

namespace fs = std::filesystem;

enum class FileKind { kSpot, kSolution, kUnknown };
FileKind file_kind(const fs::path& p);  // by extension: .ispot / .json -> spot, .isol -> solution

// A gs.spotdoc/1 document (schemas/gs.spotdoc.v1.json). A bare gs.spot/1 file is wrapped on load.
struct SpotDocument {
  nlohmann::json doc = nlohmann::json::object();

  static SpotDocument load(const fs::path& file);         // throws std::runtime_error with a message
  static SpotDocument parse(const std::string& text);     // gs.spotdoc/1 or gs.spot/1 text; throws
  static SpotDocument from_spot_json(const std::string& spot_json, const std::string& name);
  void save(const fs::path& file) const;                  // pretty, key-sorted, atomic (tmp + rename)
  std::string text() const;                               // as save() writes it

  std::string name() const;                               // "S3 SRP BB vs BTN 100bb - QsJh2h" or ""
  void set_name(const std::string& n);
  std::string spot_json() const;                          // the "spot" member, compact
  // Engine options and targets: the document's, else the settings' defaults (gui.md §2.3 Calculation).
  gs::api::EngineOptions engine_options(const gs::app::Settings& s) const;
  gs::api::Targets targets(const gs::app::Settings& s) const;
  std::string board() const;                              // "QsJh2h"
  // Record a saved solution (gs.spotdoc/1 "solutions", newest last).
  void add_solution(const std::string& file, const std::string& solution_id, double metric);
  bool operator==(const SpotDocument& o) const { return doc == o.doc; }
};

// Bundled example spots offered by File ▸ New from Template and Tree ▸ Templates.
struct Template {
  std::string title;
  fs::path file;
};
// Templates in the first existing directory of `dirs` (sorted by file name).
std::vector<Template> list_templates(const std::vector<fs::path>& dirs);
// Where the templates are: next to the executable (Linux: <exe dir>/templates; macOS bundle:
// Contents/Resources/Templates), then the source tree's schemas/examples (development builds).
std::vector<fs::path> template_dirs(const fs::path& executable, const fs::path& source_dir);

// File ▸ Open Recent (most recent first, at most kMax, existing files only when listed).
class RecentFiles {
 public:
  static constexpr size_t kMax = 10;
  explicit RecentFiles(fs::path file) : file_(std::move(file)) {}
  void load();
  void save() const;
  void add(const fs::path& p);
  void clear();
  std::vector<fs::path> list() const;  // existing files only
 private:
  fs::path file_;
  std::vector<std::string> items_;
};

// Per-document window state: geometry in logical pixels plus the browser state (tab, view, node path).
struct WindowState {
  double x = 0, y = 0, width = 0, height = 0;  // width 0 = none recorded
  bool has_position = false, maximized = false;
  std::string tab, view, path;  // "tree"/"browser", ViewState::encode(), canonical node path
  bool show_log = true;
  bool operator==(const WindowState&) const = default;
};

class WindowStateStore {
 public:
  explicit WindowStateStore(fs::path file) : file_(std::move(file)) {}
  void load();
  void save() const;
  // Key: the document's absolute path, or "untitled" (the last untitled window's geometry).
  static std::string key_for(const fs::path& document);
  std::optional<WindowState> get(const std::string& key) const;
  // Stores `s` as the most recently used entry; beyond kMax entries the least recently used one goes
  // (never `key` itself, never "untitled").
  void put(const std::string& key, const WindowState& s);
  size_t size() const { return states_.size(); }
  static constexpr size_t kMax = 200;
 private:
  struct Entry {
    WindowState state;
    uint64_t used = 0;  // put() order (persisted as "used"; files without it count as oldest)
  };
  fs::path file_;
  std::map<std::string, Entry> states_;
  uint64_t clock_ = 0;
};

// Atomic text write (temporary file in the same directory + rename).
void write_text_atomic(const fs::path& file, const std::string& text);
std::string read_text(const fs::path& file);  // throws std::runtime_error

}  // namespace isolver
