// C3' app core: LibraryModel, the toolkit-free model behind the Library window (gui.md §2.11, §3.8, §6.3 U5;
// contract C11, gui_contracts.md §4.6; MC0b old-version listing).
//
// Owns one gs::api::Store* and runs every blocking disk / SQLite call on a QueryWorker off the UI thread,
// posting snapshots back through UiPoster. Also discovers unsolved .ispot documents under Trees/ ("Spots
// without solution") and old-version files (gs.sol/1, gs.spot/1, gs.spotdoc/1) so the Library lists them as
// "Made by an older version" instead of hiding them in scan-error counts. UI thread only (except the internal
// worker tasks).
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/query_worker.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

using StoreRef = std::shared_ptr<gs::api::Store>;
StoreRef adopt_store(gs::api::Store* retained);

struct LibraryFile {
  std::string path;
  std::string relative;
  uint64_t bytes = 0;
  std::string mtime;
  bool missing = false;
};

struct LibrarySeat {
  int index = 0;
  std::string id;
  std::string role;
  std::optional<double> ev;
  std::optional<double> equity;
  std::optional<double> mes;
};

struct LibraryRecord {
  std::string solution_id;
  std::string spot_key;
  std::string parent_id;
  std::string title;
  std::string save_mode;  // "standard" | "full" | ...
  std::string engine;
  std::string engine_version;
  std::string backend;
  std::string created;
  int64_t iterations = 0;
  std::optional<double> wall_s;
  std::optional<double> exploitability_pct;
  bool isomorphism = false;
  std::string variant;
  std::string board;
  std::string street;
  double pot = 0;
  double eff_stack = 0;
  double bb = 0;
  double rake_pct = 0;
  std::vector<LibrarySeat> seats;
  std::vector<std::string> tags;
  std::vector<LibraryFile> files;
  bool missing = false;

  std::string primary_path() const;
  std::string file_name() const;
  uint64_t bytes() const;
  bool resumable() const { return save_mode == "full" && !missing; }
};

struct LibraryDetail {
  LibraryRecord record;
  std::string spot_json;
  std::string provenance_json;
  std::optional<double> exploitability_chips;
  int64_t tree_nodes = 0;
  std::vector<std::pair<float, float>> trace;  // (seconds, exploitability_pct) for Sparkline
};

struct LibrarySpotDoc {
  std::filesystem::path path;
  std::string relative;
  std::string title;
  std::string board;
  std::string spot_key;
  std::string summary;  // e.g. "QsJh2h · pot 55.0 · 97.5bb"
  uint64_t bytes = 0;
};

struct LibraryIssueItem {
  std::filesystem::path path;
  std::string relative;
  std::string file_name;
  uint64_t bytes = 0;
  bool is_legacy = false;    // true for gs.sol/1 or gs.spot/1 ("Made by an older version")
  bool is_solution = true;   // true = .isol, false = .ispot
  std::string status_label;  // "Made by an older version" or "Unreadable file"
  std::string message;
};

struct LibraryTagCount {
  std::string tag;
  int count = 0;
};

struct LibraryFolderCount {
  std::string folder;  // relative folder under library root, e.g. "Solutions/SRP"
  std::string label;
  int count = 0;
};

enum class LibrarySection : uint8_t {
  kAll,
  kRecent,
  kFull,
  kUnsolvedSpots,
  kOlderVersion,
  kFolder,
  kTag,
};

enum class LibrarySort : uint8_t { kCreated, kTitle, kExploitability, kBoard, kBytes };

// Display-ready list row for the Library window's centre pane (C10' contract: no logic in .slint).
struct LibraryRow {
  enum class Kind : uint8_t { kGroupHeader, kSolution, kSpotDoc, kIssue };
  Kind kind = Kind::kSolution;
  int index = -1;  // index into records(), unsolved_spots(), or issues()
  std::string title;
  std::string subtitle;  // file name / relative path
  std::string badge;     // "Full", "Standard", "Made by an older version", "No solution", "Missing"
  std::string detail;    // "0.29% pot · it 439 · 12.4 MB"
  std::string tags_text;
  bool missing = false;
  bool legacy = false;
  bool resumable = false;
};

// Parse comma-separated tag text into cleaned tag strings (trimmed, empty parts skipped).
std::vector<std::string> parse_tags_input(std::string_view text);
std::string format_tags_input(const std::vector<std::string>& tags);

class LibraryModel {
 public:
  static constexpr int kRecentLimit = 50;

  explicit LibraryModel(UiPoster post_to_ui);
  ~LibraryModel();
  LibraryModel(const LibraryModel&) = delete;
  LibraryModel& operator=(const LibraryModel&) = delete;

  // Opens (or switches to) the library at `root` and scans it off the UI thread.
  void set_root(const std::filesystem::path& root);
  const std::filesystem::path& root() const { return root_; }
  // Thread-safe Store accessors (for DeepLinkRouter); null until the async set_root() finishes.
  gs::api::Store* store() const { return store_.get(); }
  StoreRef store_ref() const { return store_; }

  // Asynchronous Store operations (all run on QueryWorker; post back through UiPoster and call on_changed).
  void rescan();
  void add_file(const std::filesystem::path& file);
  void query();
  void load_detail(const std::string& solution_id);
  void set_tags(const std::string& solution_id, const std::vector<std::string>& tags);
  void remove_solution(const std::string& solution_id, bool delete_file);
  void delete_disk_file(const std::filesystem::path& file);

  // Filter / view controls (re-query or rebuild rows immediately).
  void set_section(LibrarySection section, std::string arg = {});
  void set_search(std::string text);
  void set_sort(LibrarySort sort, bool descending);
  void set_group_by_spot(bool on);

  LibrarySection section() const { return section_; }
  const std::string& section_arg() const { return section_arg_; }
  const std::string& search() const { return search_; }
  LibrarySort sort() const { return sort_; }
  bool descending() const { return descending_; }
  bool group_by_spot() const { return group_by_spot_; }

  // Read state (UI thread).
  bool scanning() const { return scanning_; }
  bool loading() const { return loading_; }
  int total_solutions() const { return total_solutions_; }
  int full_solutions_count() const { return full_count_; }
  int legacy_count() const;
  const std::vector<LibraryRecord>& records() const { return records_; }
  const std::vector<LibrarySpotDoc>& unsolved_spots() const { return unsolved_spots_; }
  const std::vector<LibraryIssueItem>& issues() const { return issues_; }
  const std::vector<LibraryTagCount>& tags() const { return tags_; }
  const std::vector<LibraryFolderCount>& folders() const { return folders_; }
  const std::vector<LibraryRow>& rows() const { return rows_; }
  const std::optional<LibraryDetail>& detail() const { return detail_; }
  const std::string& search_error() const { return search_error_; }
  // The list stops at a limit (2000 rows): how many records the query matched in all.
  int listed_total() const { return listed_total_; }
  const std::string& status_text() const { return status_text_; }
  const std::string& last_error() const { return error_; }

  // True when no background task is queued or running.
  bool idle() const { return worker_.idle(); }

  std::function<void()> on_changed;

 private:
  void post(UiTask task);
  void rebuild_rows();
  void notify();

  UiPoster post_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::filesystem::path root_;
  StoreRef store_;
  uint64_t root_gen_ = 0;
  uint64_t query_gen_ = 0;
  uint64_t detail_gen_ = 0;

  LibrarySection section_ = LibrarySection::kAll;
  std::string section_arg_;
  std::string search_;
  LibrarySort sort_ = LibrarySort::kCreated;
  bool descending_ = true;
  bool group_by_spot_ = false;

  bool scanning_ = false;
  bool loading_ = false;
  int total_solutions_ = 0;
  int full_count_ = 0;
  int listed_total_ = 0;
  std::vector<LibraryRecord> records_;
  std::vector<LibrarySpotDoc> unsolved_spots_;
  std::vector<LibraryIssueItem> issues_;
  std::vector<LibraryTagCount> tags_;
  std::vector<LibraryFolderCount> folders_;
  std::vector<LibraryRow> rows_;
  std::optional<LibraryDetail> detail_;
  std::string search_error_;
  std::string status_text_;
  std::string error_;
  std::vector<std::filesystem::path> pending_add_files_;
  // Declared last so it is destroyed first: its destructor joins a running task (which calls post() and reads
  // alive_ / post_) while every other member is still alive.
  QueryWorker worker_;
};

}  // namespace gs::app
