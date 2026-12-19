// U10: Slint controller for runout analysis in one Document window (gui.md §2.8, §6.3 U10;
// ui_layout_plan.md §3.2, §3.5, §4). Owns three gs::app::RunoutsModel fetchers:
//  * browser_runouts_: feeds Browser top-right Box #2 ("Frequency across runouts") and the optional
//    Runout Strip (View ▸ Runout Strip);
//  * window_runouts_: feeds the per-document RunoutsWindow (Analysis ▸ Runouts (Hotness) ⇧⌘H);
//  * picker_runouts_: feeds NavCardPicker's optional "Colour by:" metric overlay (independent of the
//    Browser's current street, e.g. opening the Turn picker while viewing a River node).
// Event-loop thread only.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app.h"
#include "app/runouts_model.hpp"
#include "app/workspace.hpp"

namespace isolver {

class App;
class Document;

class RunoutsController {
 public:
  RunoutsController(App& app, Document& doc, gs::app::Workspace& ws);
  ~RunoutsController();
  RunoutsController(const RunoutsController&) = delete;
  RunoutsController& operator=(const RunoutsController&) = delete;

  void show();
  void hide();
  // PL7e (pl7e.md §3): the Browser's pin changed: the Focus control offers the pinned group.
  void sync_focus_offer();
  // The Focus control (the window's chip; the gate calls it like the chip): on with the offered group, off.
  void toggle_focus();
  void detach();  // parent Document is closing: unbind all callbacks, detach Workspace, hide window
  void apply_settings();
  void sync_from_browser(bool force = false);
  void sync_picker();

  bool visible() const { return visible_; }
  slint::ComponentHandle<RunoutsWindow>* window() { return win_ ? &*win_ : nullptr; }
  const gs::app::RunoutsModel& browser_model() const { return browser_runouts_; }
  const gs::app::RunoutsModel& window_model() const { return window_runouts_; }
  const gs::app::RunoutsModel& picker_model() const { return picker_runouts_; }
  const gs::app::RunoutFocusModel& focus_model() const { return window_focus_; }
  bool focus_on() const { return focus_on_; }
  const gs::app::RunoutFocusTarget& focus_target() const { return focus_target_; }
  const gs::app::RunoutFocusTarget& focus_offer() const { return focus_offer_; }

 private:
  struct ContextInfo {
    std::optional<gs::app::RunoutTemplate> tpl;
    std::vector<int32_t> board_before_deal;
    double pot = 0;
  };

  void bind_browser_bridges();
  void unbind_browser_bridges();
  void ensure_window();
  void bind_window();
  void unbind_window();

  std::string stale_marker(const gs::api::RunoutReport& rep) const;  // " · @ it N" while it lags the solve
  uint64_t current_cache_key() const;
  ContextInfo browser_context() const;
  ContextInfo picker_context(const std::string& chance_path, int current_card) const;
  gs::app::RunoutGridOptions make_grid_options(const gs::app::RunoutMetricChoice& metric,
                                               const gs::app::RunoutFilter& filter,
                                               const std::vector<int32_t>& board, int current_card,
                                               double pot) const;

  void request_browser(bool force);
  void request_window(bool force);
  void request_picker(bool force);

  void apply_browser_box();
  void apply_strip();
  void apply_window();
  void apply_picker();

  void navigate_to_runout(const std::string& path);
  void request_focus();  // PL7e: (re)starts the focus queries of the window's report


  App& app_;
  Document& doc_;
  gs::app::Workspace* ws_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  gs::app::RunoutsModel browser_runouts_;
  gs::app::RunoutsModel window_runouts_;
  gs::app::RunoutsModel picker_runouts_;

  // Browser Box #2 & Runout Strip state
  ContextInfo browser_ctx_;
  std::vector<gs::app::RunoutMetricChoice> strip_choices_;
  std::string strip_metric_id_ = "strategy";
  bool strip_sort_by_value_ = false;
  std::shared_ptr<slint::VectorModel<FreqBoxRowData>> runout_box_rows_;
  std::shared_ptr<slint::VectorModel<GridBandData>> runout_box_mix_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> strip_metric_labels_;
  std::shared_ptr<slint::VectorModel<RunoutStripCardData>> strip_cards_;

  // RunoutsWindow state
  std::optional<slint::ComponentHandle<RunoutsWindow>> win_;
  bool visible_ = false;
  bool follow_browser_ = true;
  int active_tab_ = 0;
  ContextInfo window_ctx_;
  std::vector<gs::app::RunoutMetricChoice> window_choices_;
  std::string window_metric_id_ = "strategy";
  gs::app::RunoutFilter window_filter_;
  int table_sort_col_ = 0;
  bool table_sort_desc_ = true;
  bool table_focus_col_ = false;  // PL7e: the last table built had the focus column (index 1)
  std::string cached_table_tsv_;

  std::shared_ptr<slint::VectorModel<RunoutMetricData>> win_metrics_;
  std::shared_ptr<slint::VectorModel<RunoutCellData>> win_cells_;
  std::shared_ptr<slint::VectorModel<RunoutCellData>> win_suit_avgs_;
  std::shared_ptr<slint::VectorModel<slint::Color>> win_suit_colors_;
  std::shared_ptr<slint::VectorModel<slint::Color>> win_legend_stops_;
  std::shared_ptr<slint::VectorModel<RunoutShortlistData>> win_highest_;
  std::shared_ptr<slint::VectorModel<RunoutShortlistData>> win_lowest_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> win_table_cols_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> win_table_tips_;  // PL7e: column tooltips

  // PL7e group focus: the offered group (the Browser's pin), the latched one while Focus is on, its fetcher.
  gs::app::RunoutFocusModel window_focus_;
  gs::app::RunoutFocusTarget focus_offer_;
  gs::app::RunoutFocusTarget focus_target_;
  bool focus_on_ = false;
  std::shared_ptr<slint::VectorModel<RunoutTableRowData>> win_table_rows_;

  // Card picker colouring state
  std::string picker_chance_path_;
  int picker_current_card_ = -1;
  ContextInfo picker_ctx_;
  std::vector<gs::app::RunoutMetricChoice> picker_choices_;  // scalar metrics only (index 0 in UI = Off)
  int picker_metric_index_ = 0;                              // 0 = Off, 1..N = picker_choices_[index - 1]
  std::string picker_metric_id_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> pick_metric_labels_;
  std::shared_ptr<slint::VectorModel<slint::Color>> pick_metric_colors_;
  std::shared_ptr<slint::VectorModel<slint::Color>> pick_metric_text_colors_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> pick_metric_values_;

  bool last_running_ = false;
  bool last_strip_on_ = false;
  const gs::api::Solution* last_source_ = nullptr;
};

}  // namespace isolver
