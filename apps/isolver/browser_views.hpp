// S2 U4b: the browser's content views of one document window (gui.md §2.5-§2.7): the toolkit side of the
// BrowserViews component (ui/browser/views.slint). It owns the views' state and models and feeds the
// window's `ViewsBridge` global:
//
//  * the strategy grid (StrategyGridFeed) with the hover / pin / selection / focus / ⌥ freeze interaction
//    (GridInteraction), the action filter (ActionFilter, filter_view), the heat legend in the value views,
//    the Show Folded Hands outlines and the cell context menu (copy range / combos, pin, selection);
//  * the NODE values panel ("values @ it N", Refresh) and the VIEW column (modes, grid player, units);
//  * the action summary, the combo detail (suit matrix, sort, Copy, ⌥ freeze) and the dock (Log).
//
// The logic is the app core's (src/app/views.hpp, grid_model.hpp, pk_grid.hpp, pk_combo.hpp); this class
// only converts and wires. The document window (document.cpp) calls bind() once and apply_*() when the
// browser model or the view changed; clicks that are catalog commands (view.*, nav.refresh) go back to it
// through Host::command, so menus, shortcuts and these controls share one path (Workspace::perform).
// UI thread only.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/settings.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"

namespace isolver {

class BrowserViews {
 public:
  struct Host {
    std::function<void(std::string_view)> command;                       // a catalog command id
    std::function<void(const std::string&)> emit;                        // the event log (gate, --measure)
    std::function<void(const std::string&, const std::string&)> copy;  // text, what ("range of AKs")
    std::function<void(const std::string&)> status;                      // the status line
    std::function<const gs::app::Settings&()> settings;
    std::function<void()> copy_log, copy_last_log, clear_log;
  };

  BrowserViews(slint::ComponentHandle<DocumentWindow>& window, Host host);
  // Replaces the bridge's handlers with no-ops: the window outlives this object (it is the Document's
  // earlier member), and tearing its items down can still report a hover.
  ~BrowserViews();
  BrowserViews(const BrowserViews&) = delete;
  BrowserViews& operator=(const BrowserViews&) = delete;

  // Binds the models and callbacks to the window's ViewsBridge. The dock's Log shows the window's log
  // model through the frame's log-lines / log-scroll-tick (not the bridge: a LogPane's scroll timer driven
  // by a global property fired after its window was destroyed on Linux).
  void bind(gs::app::Workspace* ws);
  void detach() { ws_ = nullptr; }  // the Workspace is gone (window closing): every call is a no-op

  // A new browser snapshot (navigation, refresh, a view change re-derived the grid): everything.
  void apply_snapshot();
  // Loading / error / source changes and view-state changes (mode, units, grid player, panels): the
  // VIEW column, the panels' visibility, the NODE panel's Refresh state, the loading dim.
  void apply_state();
  void apply_grid();   // the grid, the summary, the heat legend and the context menu (interaction, filter)
  void apply_combo();  // the combo detail of GridInteraction::detail_class()
  // Esc (gui.md §2.12, gui_s1_integration.md): the pin and focus cell, then the selection, then the filter.
  void escape();

  const gs::app::GridInteraction& interaction() const { return interaction_; }
  const gs::app::ActionFilter& filter() const { return filter_; }
  const gs::app::ComboTable& combo_table() const { return combo_table_; }
  int context_cell() const { return context_cell_; }
  int dock_tab() const { return dock_tab_; }
  std::vector<int> folded() const { return folded_; }

  // The context menu's commands (also what the gate runs on macOS, where the menu is a native popup).
  void cell_menu(std::string_view id);

 private:
  const ViewsBridge& bridge() const;
  const gs::app::BrowserSnapshot* snapshot() const;
  void apply_menus();
  void apply_node();
  void apply_column();
  void update_folded();

  slint::ComponentHandle<DocumentWindow>& window_;
  Host host_;
  gs::app::Workspace* ws_ = nullptr;

  pk::StrategyGridFeed grid_;
  pk::ActionSummaryFeed summary_;
  pk::ComboDetailFeed combo_;
  pk::HeatLegendFeed heat_;
  std::shared_ptr<slint::VectorModel<MenuEntry>> menu_copy_, menu_select_, menu_later_;
  std::shared_ptr<slint::VectorModel<NodeSeatData>> seats_;
  std::shared_ptr<slint::VectorModel<ViewOptionData>> modes_, players_, units_, freqs_;
  std::shared_ptr<slint::VectorModel<DockTabData>> dock_tabs_;
  std::shared_ptr<slint::VectorModel<int>> outlined_;

  gs::app::GridInteraction interaction_;
  gs::app::ActionFilter filter_;
  std::string filter_path_;  // the node the filter applies to (cleared on navigation)
  gs::app::ComboSort combo_sort_ = gs::app::ComboSort::kEv;
  bool combo_descending_ = true;
  gs::app::ComboTable combo_table_;  // the shown table (Copy, header clicks)
  int context_cell_ = -1;            // the cell a right click opens the menu for (the last hovered)
  int dock_tab_ = gs::app::kDockLogTab;
  std::vector<int> folded_;
  // Starting ranges per seat for Show Folded Hands, cached per source. A weak reference, not an address: a
  // later Solution may be allocated where a freed one was.
  std::weak_ptr<gs::api::Solution> initial_for_;
  std::vector<std::vector<float>> initial_;
};

}  // namespace isolver
