// UA5 (docs/design/unified_app.md §3.8, docs/design/ua5.md, gui_contracts.md §4.22): the rake editor sheet of a
// document window and the heads-up tree tab's "from structure" row, on RakeEditorState (ui/files/rake_editor.slint).
// The sheet's state is gs::app::RakeEditorModel over the app's rake library (AppModel::rake_library, shared by every
// window: a save or delete shows in the other windows at their next poll). Opened from the preflop tab's Rake ▸
// Custom... it offers Use, which writes the rake into the document (PreflopTabModel::apply_rake, one undo step);
// from the tree tab's "Edit structures…" it edits the library only.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "app.h"
#include "app/rake_editor.hpp"

namespace gs::app {
class PreflopTabModel;
class TreeTabModel;
}  // namespace gs::app

namespace isolver {

// RakeEditorState.geometry ids below 0 (rows of the library are their index).
namespace rake_geo {
enum : int {
  kUse = -1, kSave = -2, kDelete = -3, kClose = -4, kAddTier = -5,
  kName = -10, kPct = -11, kCap = -12, kNoFlopNoDrop = -13, kTierBy = -14,
  kTreeStructure = -20, kTreePlayers = -21, kTreeEditLink = -22,
  kTier0 = -100,  // - 3 row - {0 players, 1 cap, 2 Remove}
};
}  // namespace rake_geo

class RakeEditorController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> event;   // instrumentation (gate)
    std::function<gs::app::PreflopTabModel*()> preflop;  // null in a heads-up window
    std::function<gs::app::TreeTabModel*()> tree;        // null in a preflop window
    std::function<void()> changed;     // the document's rake changed here: refresh the tab, title, menus
    std::function<void()> library;     // the library changed: the preflop tab's Rake choice lists it again
    std::function<void()> covered;     // the sheet opened: no tooltip under it
    std::function<void()> closed;      // the sheet closed: focus back to the tab
  };
  RakeEditorController(gs::app::RakeLibrary& library, DocumentWindow& window, Host host);
  ~RakeEditorController();
  RakeEditorController(const RakeEditorController&) = delete;
  RakeEditorController& operator=(const RakeEditorController&) = delete;

  // Opens the sheet on the document's rake (preflop: Use offered) or on the library (the tree tab's link).
  void open(gs::app::RakeEditorModel::Purpose purpose);
  void close();
  void redraw() { push(true); }  // the fields and tier rows show the model's texts (the gate's typed callbacks)
  bool is_open() const { return model_.is_open(); }
  const gs::app::RakeEditorModel& model() const { return model_; }
  gs::app::RakeEditorModel& model() { return model_; }
  // Where a control (rake_geo) or a library row is, in window coordinates; nullopt until drawn (or closed).
  struct Rect {
    float x = 0, y = 0, width = 0, height = 0;
  };
  std::optional<Rect> geometry(int id) const;
  // The window's poll timer and every document change: the tree row follows the document and the library.
  void tick();
  void detach();  // the window is closing

 private:
  void bind();
  void push(bool texts);  // texts: the fields and tier rows get new texts (not while typing)
  void push_tree(bool force);
  void use();
  void event(const std::string& e) { if (host_.event) host_.event(e); }
  void status(const std::string& s) { if (host_.status) host_.status(s); }

  gs::app::RakeLibrary& lib_;
  DocumentWindow& window_;
  Host host_;
  gs::app::RakeEditorModel model_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  bool detached_ = false;
  int text_rev_ = 0;
  std::map<int, Rect> geo_;
  uint64_t lib_rev_ = ~uint64_t(0);  // the library revision the tab lists were pushed for
  std::string tree_key_;             // what the tree row shows (pushed when it changes)
};

}  // namespace isolver
