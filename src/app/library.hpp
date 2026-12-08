// C3' app core: the user-visible library folders (gui.md D21, §3.8): `<root>/Trees` (spot documents and
// templates), `<root>/Ranges` (Pio-syntax .txt files, subfolders as submenus: Load ▾ / Save, U3) and
// `<root>/Solutions` (.isol). The root is Settings ▸ Files ▸ library location (default ~/Documents/iSolver,
// paths.hpp). Plain std::filesystem; the SQLite index is v0.2 (C11). Favorites (D32, D36) live in
// `<root>/favorites.json`.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

// Creates the root and its three folders; false with `error` when that fails.
bool ensure_library(const std::filesystem::path& root, std::string* error = nullptr);

// One node of the Ranges menu: a folder (children) or a range file.
struct RangeEntry {
  std::string title;  // file stem or folder name
  std::filesystem::path path;
  bool folder = false;
  std::vector<RangeEntry> children;  // folders first, then files; each sorted case-insensitively
};
// The Ranges folder as a tree (hidden files skipped; depth-limited to 8). Empty when it does not exist.
std::vector<RangeEntry> list_ranges(const std::filesystem::path& root);
// The range text of a range file: its content with line breaks and surrounding whitespace folded into
// one line ("AA,KK,\nQQ" -> "AA,KK,QQ"). nullopt when unreadable.
std::optional<std::string> load_range_file(const std::filesystem::path& file, std::string* error = nullptr);
// The file save_range_file writes for `relative` (S2 U3: Save… asks before replacing it). nullopt for an
// empty name.
std::optional<std::filesystem::path> range_file_path(const std::filesystem::path& root, const std::string& relative,
                                                     std::string* error = nullptr);
// Writes `text` to `<root>/Ranges/<relative>.txt` (subfolders created; each component sanitized). Returns
// the file, or nullopt with `error`.
std::optional<std::filesystem::path> save_range_file(const std::filesystem::path& root, const std::string& relative,
                                                     const std::string& text, std::string* error = nullptr);

// Templates for File ▸ New from Template: the built-in ones (schemas/examples, shipped with the app) and the
// user's Trees folder, each sorted by file name.
struct SpotTemplate {
  std::string id;     // file stem ("S3_QsJh2h")
  std::string title;  // the document's name, else the stem
  std::filesystem::path path;
  bool builtin = false;
};
std::vector<SpotTemplate> list_templates(const std::filesystem::path& builtin_dir,
                                         const std::filesystem::path& library_root);

// Where Save Solution… proposes to save: `<root>/Solutions/<name>.isol`, numbered when it exists.
std::filesystem::path proposed_solution_path(const std::filesystem::path& library_root, const std::string& name);
// The same for a spot document: `<root>/Trees/<name>.ispot`.
std::filesystem::path proposed_spot_path(const std::filesystem::path& library_root, const std::string& name);

// ---- Favorites (gui.md §3.8, D36: a SolutionID + file hint + canonical path + ViewState, never a SpotKey).
struct Favorite {
  std::string solution_id;  // UUIDv7 of the solve
  std::string file;         // file hint (the .isol when it was added)
  std::string path;         // canonical node path
  std::string view;         // ViewState query string
  std::string title;        // "QsJh2h  X/B18" by default
  int64_t created = 0;      // seconds since the epoch
  bool operator==(const Favorite&) const = default;
};

class Favorites {
 public:
  explicit Favorites(std::filesystem::path file = {});  // usually <library root>/favorites.json
  const std::vector<Favorite>& items() const { return items_; }
  const std::filesystem::path& file() const { return file_; }
  // Adds (or retitles) the favorite for (solution_id, path); returns false when solution_id is empty.
  bool add(Favorite f);
  bool remove(const std::string& solution_id, const std::string& path);
  bool remove_at(size_t index);
  bool rename_at(size_t index, std::string title);
  bool contains(const std::string& solution_id, const std::string& path) const;
  std::vector<Favorite> for_solution(const std::string& solution_id) const;
  bool load(std::string* error = nullptr);
  bool save(std::string* error = nullptr) const;

 private:
  std::filesystem::path file_;
  std::vector<Favorite> items_;
};

}  // namespace gs::app
