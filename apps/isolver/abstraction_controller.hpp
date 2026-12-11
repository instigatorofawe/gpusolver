// UA7 (docs/design/unified_app.md §3.10, docs/design/ua7.md §3.4, §4, gui_contracts.md §4.24): a document window's
// side of the card-abstraction library and the app's background builds. It runs the "Card abstractions" sheet
// (AbstractionSheetState, ui/files/abstraction_sheet.slint) over gs::app::AbstractionSheetModel, the preflop tab's
// Postflop section actions (Build, Cancel, Find…, Manage…), the Browser's "Build abstraction…" for a blueprint whose
// file is missing, and the window's waits: a build this window asked for that ends writes its fingerprint into the
// document (and starts the solve), or reopens the browsed solution with the new file. The library and the builds are
// the app's (AppModel): a build goes on when its window closes.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app.h"
#include "app/abstraction_sheet.hpp"

namespace gs::app {
class PreflopTabModel;
class Workspace;
}  // namespace gs::app

namespace isolver {

class App;

// AbstractionSheetState.geometry ids below 0 (rows of the library are their index).
namespace abs_geo {
enum : int {
  kLibraryTab = -1, kNewTab = -2, kClose = -3,
  kImport = -10, kName = -11, kRename = -12, kDelete = -13, kReveal = -14, kBuildSelected = -15, kUse = -16,
  kKeep = -18, kConfirmDelete = -19,
  kStartFrom = -30, kUseWhenBuilt = -31, kSolveWhenBuilt = -32, kBuild = -33,
  kField0 = -40,  // - field (AbstractionSheetModel::Field)
  kCancel = -50,
};
}  // namespace abs_geo

class AbstractionController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> event;               // instrumentation (gate)
    std::function<gs::app::Workspace*()> workspace;               // null while closing
    std::function<gs::app::PreflopTabModel*()> preflop;           // null in other windows
    std::function<void()> changed;     // the document's options changed here: refresh the tab, title, menus
    std::function<void()> solve;       // Solve when built: build the tree and go
    std::function<void(const std::filesystem::path&)> reopen;  // the browsed solution with this file
    std::function<void(std::function<void(std::optional<std::filesystem::path>)>)> choose_file;  // Import / Find
    std::function<void()> covered;     // the sheet opened
    std::function<void()> closed;      // the sheet closed
  };
  AbstractionController(App& app, DocumentWindow& window, Host host);
  ~AbstractionController();
  AbstractionController(const AbstractionController&) = delete;
  AbstractionController& operator=(const AbstractionController&) = delete;

  // Window commands: abstraction.library (Solve ▸ Card Abstractions…, Manage…), abstraction.new (the picker's
  // Custom...), abstraction.build (the Postflop section's Build), abstraction.cancel, abstraction.find (Find…: import
  // a file into the cache), abstraction.build_for_solution (the Browser's "Build abstraction…"). False: not ours.
  bool command(std::string_view id);
  bool can(std::string_view id) const;
  void open(gs::app::AbstractionSheetModel::Page page, const std::string& focus = {});
  void close();
  bool is_open() const { return sheet_.is_open(); }
  gs::app::AbstractionSheetModel& model() { return sheet_; }
  void redraw() { push(true); }
  struct Rect {
    float x = 0, y = 0, width = 0, height = 0;
  };
  std::optional<Rect> geometry(int id) const;
  // The window's poll timer: the strip, the library from other windows, the builds that ended (waits).
  void tick();
  void detach();

  // The waits of this window (tests, gate): by build id.
  struct Wait {
    bool use = false;     // write the fingerprint into the document
    bool solve = false;   // then build and go
    bool reopen = false;  // browse mode: reopen the solution with the file
    std::string expected; // the fingerprint the solution names (reopen)
  };
  const std::map<uint64_t, Wait>& waits() const { return waits_; }

 private:
  void bind();
  void push(bool texts);
  void push_strip();
  uint64_t start_build(const gs::api::AbstractionBuildSpec& spec, const std::string& name, Wait wait);
  void ended(const gs::app::AbstractionTaskSnapshot& s);
  void import_file(const std::filesystem::path& p, bool from_sheet);
  void event(const std::string& e) { if (host_.event) host_.event(e); }
  void status(const std::string& s) { if (host_.status) host_.status(s); }
  gs::app::PreflopTabModel* preflop() const { return host_.preflop ? host_.preflop() : nullptr; }

  App& app_;
  DocumentWindow& window_;
  Host host_;
  gs::app::AbstractionSheetModel sheet_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  bool detached_ = false;
  int text_rev_ = 0;
  std::string confirm_;  // the delete question while asked
  bool use_when_built_ = true, solve_when_built_ = true;
  std::map<int, Rect> geo_;
  std::map<uint64_t, Wait> waits_;
  std::vector<uint64_t> mine_;  // builds and imports started here (status line)
  uint64_t seen_ = 0;           // the last ended task this window looked at
  uint64_t lib_rev_ = ~uint64_t(0), builds_rev_ = ~uint64_t(0);
  std::string strip_key_;
  std::chrono::steady_clock::time_point last_refresh_{};
};

}  // namespace isolver
