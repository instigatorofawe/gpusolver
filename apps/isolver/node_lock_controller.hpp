// U11: Node Locking window controller (gui.md §2.11, ui_layout_plan.md §3.6, E10 / E10b).
// Owns one Slint NodeLockWindow per Document and binds it to gs::app::NodeLockModel. UI thread only.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app.h"
#include "app/node_lock.hpp"
#include "app/pk_grid.hpp"
#include "app/query_worker.hpp"
#include "app/settings.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"

namespace isolver {

class App;

class NodeLockController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> emit;
    std::function<void()> locks_applied;
    std::function<void(const std::string&)> rebuild_without_isomorphism;
    std::function<void(const gs::api::NodeView& before, const gs::api::NodeView& after)> open_compare_preview;
  };

  NodeLockController(App& app, gs::app::Workspace& ws, Host host);
  ~NodeLockController();
  NodeLockController(const NodeLockController&) = delete;
  NodeLockController& operator=(const NodeLockController&) = delete;

  // Opens (or brings forward) the Node Locking window on the Browser's current decision node.
  bool open(const std::vector<int>& preselect_classes = {}, const std::vector<uint8_t>& browser_filter_mask = {});
  void close();
  void detach();
  bool is_open() const { return shown_ && model_.is_open(); }

  void apply_settings();
  void sync_solving(bool solving);

  // Direct accessors for automated gate/e2e verification.
  gs::app::NodeLockModel& model() { return model_; }
  const gs::app::NodeLockModel& model() const { return model_; }
  NodeLockWindow* window() { return window_ ? window_->operator->() : nullptr; }

  // Programmatic entry points mirroring the window's callbacks (also used by gate steps).
  void trigger_save();
  void trigger_conflict_apply_class();
  void trigger_conflict_rebuild();
  void rebase_on_current_strategy();  // after a solve stops: the node's current strategy, no edits lost
  void clear_tree_locks();  // after its confirmation
  void trigger_conflict_cancel();
  bool conflict_open() const { return conflict_open_; }
  bool conflict_can_apply_class() const { return conflict_can_apply_class_; }
  bool conflict_can_rebuild() const { return conflict_can_rebuild_; }
  bool error_open() const { return error_open_; }
  bool busy() const { return busy_; }
  bool fetching() const { return fetching_; }
  void push_all();

 private:
  void ensure_window();
  void bind_window();
  void push_theme();
  void push_header_and_status();
  void push_grid_and_summary();
  void push_selection_block();
  void push_sliders_and_preview();
  void push_tiles();
  void handle_action(const std::string& id);
  void commit_slider_text(int display_index, const std::string& text);
  void show_errors(const std::vector<std::string>& lines);
  void show_conflicts(const gs::api::LockResult& r, const gs::api::LockResult& cls_check);

  App& app_;
  gs::app::Workspace* ws_;
  Host host_;
  gs::app::NodeLockModel model_;
  std::optional<slint::ComponentHandle<NodeLockWindow>> window_;

  pk::StrategyGridFeed grid_;
  pk::ActionSummaryFeed whole_summary_;
  pk::HeatLegendFeed heat_;
  std::shared_ptr<slint::VectorModel<int>> grid_locked_;
  std::shared_ptr<slint::VectorModel<int>> grid_unlocked_;
  std::shared_ptr<slint::VectorModel<float>> mini_weights_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> mini_labels_;
  std::shared_ptr<slint::VectorModel<bool>> mini_blocked_;
  std::shared_ptr<slint::VectorModel<LockSliderData>> slider_rows_;
  std::shared_ptr<slint::VectorModel<GridBandData>> preview_bands_;
  std::shared_ptr<slint::VectorModel<LockTileData>> tiles_;
  std::shared_ptr<slint::VectorModel<LockExplorerRowData>> explorer_rows_;
  std::shared_ptr<slint::VectorModel<LockConflictRowData>> conflict_rows_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> error_lines_;

  std::vector<uint8_t> browser_filter_mask_;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> explorer_masks_;
  int hovered_class_ = -1;
  int pinned_class_ = -1;
  bool frozen_ = false;
  bool shown_ = false;
  int slider_rev_ = 0;
  int expr_rev_ = 0;

  bool conflict_open_ = false;
  bool conflict_can_apply_class_ = false;
  bool conflict_can_rebuild_ = false;
  bool error_open_ = false;
  bool busy_ = false;
  bool strategy_outdated_ = false;  // opened while solving, edited, then the solve stopped
  int in_flight_ = 0;  // lock applies / clears still running on the worker (survive Cancel, close, reopen)
  bool fetching_ = false;
  uint64_t op_gen_ = 0;
  std::string pending_locks_json_;
  std::string read_only_reason_;  // Workspace::node_lock_access at open (the read-only banner)
  gs::app::ActionFilter action_filter_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  gs::app::QueryWorker worker_;  // last: joined first on destruction
};

}  // namespace isolver
