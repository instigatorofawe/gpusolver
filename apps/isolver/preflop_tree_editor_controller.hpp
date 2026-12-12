// MC21b: the Slint controller of a preflop document's Preflop Tree Editor window (docs/design/mc21.md §8; U9's
// pattern: tree_editor_controller.hpp). Owns the PreflopTreeEditorWindow and binds it to the app core's
// gs::app::PreflopTreeEditorModel; Apply writes the staged tree.edits as one document undo step ("Edit Preflop
// Tree"). Event-loop thread only.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "app.h"
#include "app/preflop_tree_editor.hpp"
#include "app/workspace.hpp"

namespace isolver {

class App;

class PreflopTreeEditorController {
 public:
  struct Host {
    std::function<void()> applied;  // the document changed here (the setup tab, title, job view)
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> event;
  };
  PreflopTreeEditorController(App& app, gs::app::Workspace& ws, Host host);
  ~PreflopTreeEditorController();
  PreflopTreeEditorController(const PreflopTreeEditorController&) = delete;
  PreflopTreeEditorController& operator=(const PreflopTreeEditorController&) = delete;

  // Opens (or raises) the window at a node: a C4 path or a selector, "" keeps the node shown (or the root).
  // Read-only in browse mode. A node asked for while staged edits exist navigates without dropping them.
  void show(const std::string& at = "");
  void hide();
  void detach();  // the Document is closing
  void apply_settings();
  void sync_from_document_if_clean();

  bool visible() const { return visible_; }
  gs::app::PreflopTreeEditorModel& model() { return model_; }
  slint::ComponentHandle<PreflopTreeEditorWindow>* window() { return win_ ? &*win_ : nullptr; }
  void request_cancel();  // Cancel / Escape / close: asks when there are staged edits
  void commit();          // Apply (the gate calls it as the button does)

 private:
  void ensure_window();
  void bind_window();
  void unbind_window();
  void push();
  void push_edits();
  void ask_question();
  void event(const std::string& e) { if (host_.event) host_.event(e); }

  App& app_;
  gs::app::Workspace* ws_;
  Host host_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  gs::app::PreflopTreeEditorModel model_;
  std::optional<slint::ComponentHandle<PreflopTreeEditorWindow>> win_;
  std::shared_ptr<slint::VectorModel<PreflopSeatChip>> seats_;
  std::shared_ptr<slint::VectorModel<PfRowData>> rows_, chips_, below_;
  std::shared_ptr<slint::VectorModel<int>> chip_rows_;
  std::shared_ptr<slint::VectorModel<PreflopSpotRow>> spots_;
  std::shared_ptr<slint::VectorModel<PfTermData>> terms_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> anchors_;
  std::shared_ptr<slint::VectorModel<PfEditData>> edits_;
  std::vector<int> spot_index_;
  std::string edits_key_;
  bool visible_ = false;
  bool spots_open_ = false;
  bool pending_apply_ = false;
  bool asking_ = false;
  bool clear_size_ = false;
  size_t synced_spot_rev_ = ~size_t(0);
  gs::app::PfEditFilter filter_ = gs::app::PfEditFilter::kAll;
};

}  // namespace isolver
