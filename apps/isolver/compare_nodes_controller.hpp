// U11: Compare Nodes window controller (gui.md §2.11, ui_layout_plan.md §3.6).
// Owns one Slint CompareNodesWindow per Document and binds it to gs::app::CompareNodesModel. UI thread only.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "app.h"
#include "app/compare_nodes.hpp"
#include "app/query_worker.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"

namespace isolver {

class App;

class CompareNodesController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> emit;
  };

  CompareNodesController(App& app, gs::app::Workspace& ws, Host host);
  ~CompareNodesController();
  CompareNodesController(const CompareNodesController&) = delete;
  CompareNodesController& operator=(const CompareNodesController&) = delete;

  // Opens Compare Nodes using Workspace::compare_before() vs compare_after() (or live query).
  bool open_workspace_compare();
  // Opens Compare Nodes comparing an arbitrary Before/After pair (e.g. Original vs Adjusted in Node Locking).
  bool open_pair(const gs::api::NodeView& before, const gs::api::NodeView& after, std::string before_label,
                 std::string after_label, bool live_refreshable = false);
  void close();
  void detach();
  bool is_open() const { return shown_ && model_.valid(); }
  bool busy() const { return busy_; }

  void apply_settings();
  void refresh_after();

  gs::app::CompareNodesModel& model() { return model_; }
  const gs::app::CompareNodesModel& model() const { return model_; }
  CompareNodesWindow* window() { return window_ ? window_->operator->() : nullptr; }
  void push_all();

 private:
  void ensure_window();
  void bind_window();
  void push_theme();
  void push_grids();
  void push_summary();
  void push_combos();

  App& app_;
  gs::app::Workspace* ws_;
  Host host_;
  gs::app::CompareNodesModel model_;
  std::optional<slint::ComponentHandle<CompareNodesWindow>> window_;

  pk::StrategyGridFeed before_grid_;
  pk::StrategyGridFeed after_grid_;
  pk::StrategyGridFeed diff_grid_;
  pk::HeatLegendFeed heat_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> seat_labels_;
  std::shared_ptr<slint::VectorModel<CompareSeatData>> seat_deltas_;
  std::shared_ptr<slint::VectorModel<CompareActionData>> action_deltas_;
  std::shared_ptr<slint::VectorModel<CompareComboData>> combo_rows_;

  bool live_refreshable_ = false;
  bool shown_ = false;
  bool busy_ = false;
  uint64_t op_gen_ = 0;
  int hovered_class_ = -1;
  int pinned_class_ = -1;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  gs::app::QueryWorker worker_;  // last: joined first on destruction
};

}  // namespace isolver
