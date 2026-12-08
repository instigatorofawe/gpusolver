// U9: Slint controller for the per-document Tree Editor window (Preview Tree / Tree ▸ Tree Editor… ⌥⌘E;
// gui.md §2.11, §6.3 U9; ui_layout_plan.md §3.3, §4). Owns the Slint TreeEditorWindow and binds it to the
// app core's gs::app::TreeEditorModel. Event-loop thread only.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "app.h"
#include "app/tree_editor_model.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"

namespace isolver {

class App;

class TreeEditorController {
 public:
  TreeEditorController(App& app, gs::app::Workspace& ws, std::function<void()> on_applied,
                       std::function<void(const std::string&)> on_status = {},
                       std::function<void(const std::string&)> on_event = {});
  ~TreeEditorController();
  TreeEditorController(const TreeEditorController&) = delete;
  TreeEditorController& operator=(const TreeEditorController&) = delete;

  void show();
  void hide();
  void detach();  // parent Document is closing: unbind callbacks, detach Workspace, and hide window
  void apply_settings();
  void refresh_from_document();
  void sync_from_document_if_clean();

  bool visible() const { return visible_; }
  gs::app::TreeEditorModel& model() { return model_; }
  slint::ComponentHandle<TreeEditorWindow>* window() { return win_ ? &*win_ : nullptr; }

 private:
  void request_cancel();  // Cancel / Escape / close: asks when there are unapplied edits
  void ensure_window();
  void bind_window();
  void unbind_window();
  void apply();
  void apply_edit_rows();
  void commit_and_close();

  App& app_;
  gs::app::Workspace* ws_;
  std::function<void()> on_applied_;
  std::function<void(const std::string&)> on_status_;
  std::function<void(const std::string&)> on_event_;

  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  gs::app::TreeEditorModel model_;
  std::optional<slint::ComponentHandle<TreeEditorWindow>> win_;
  pk::LineFeed line_;
  std::shared_ptr<slint::VectorModel<TreeProvenanceRowData>> prov_rows_;
  std::shared_ptr<slint::VectorModel<TreeEditRowData>> edit_rows_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> seat_options_;

  bool visible_ = false;
  bool pending_apply_ = false;
  size_t synced_spot_rev_ = ~size_t(0);
  gs::app::TreeEditFilter filter_ = gs::app::TreeEditFilter::kAll;
  bool clear_add_on_next_ok_ = false;
  bool clear_replace_on_next_ok_ = false;
  bool clear_cap_on_next_ok_ = false;
};

}  // namespace isolver
