// C3' app core: BrowserModel, the Browser tab of one Spot window (gui.md §2.5-§2.8, §3.5 "Navigation
// pipeline", D7, D35).
//
// Lives on the UI thread. A navigation is ONE Solution::navigate() round trip (line headers + node view),
// run on the model's QueryWorker; the derived GridModel is built there too, then the result is posted back
// with the UiPoster and applied only if it is still the newest request (latest wins). A newer request
// raises the epoch watermark and calls Solution::cancel_before(), so a query waiting for a batch boundary is
// woken and answered kCancelled at once (D7). View changes (mode, grid seat, units, palette) re-derive the
// grid from the current snapshot on the UI thread without a query (D6: microseconds to a millisecond).
//
// v0.1 history: Back / Forward over paths, each entry keeping its last snapshot (gui.md D8); the NodeCache
// and prefetch are v0.2.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/grid_model.hpp"
#include "app/job_model.hpp"
#include "app/query_worker.hpp"
#include "app/view_state.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

struct BrowserSnapshot {
  std::shared_ptr<const gs::api::NavResult> nav;  // line (root .. node) and the node view; never null
  GridModel grid;                                 // derived for the current view and appearance
  uint32_t fields = 0;                            // gs::api::Fields the node was queried with
  uint64_t epoch = 0;
  double latency_ms = 0;  // request -> applied on the UI thread
  const gs::api::NodeView& node() const { return nav->node; }
};

// Presentation settings the grid needs besides the ViewState (from Settings ▸ Appearance).
struct GridAppearance {
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  bool fill_by_weight = true;
  double big_blind = 2;
};

class BrowserModel {
 public:
  explicit BrowserModel(UiPoster post_to_ui);
  ~BrowserModel();  // cancels the outstanding query and joins the query thread
  BrowserModel(const BrowserModel&) = delete;
  BrowserModel& operator=(const BrowserModel&) = delete;

  // A live solution (JobModel::solution()) or a loaded one; nullptr clears. Resets the history and goes to
  // `path` (default: the root).
  void set_source(SolutionRef source, const std::string& path = "-");
  const SolutionRef& source() const { return source_; }

  // Navigation (each one query; the previous outstanding one is cancelled).
  void go_to(const std::string& path);     // new history entry (drops the forward entries)
  void refresh(bool with_values = false);  // re-query the current node (new iteration / Refresh)
  void take_action(int engine_index);      // child through action `engine_index` of the current node
  void up();                               // parent node ("X/B18" -> "X"; root stays)
  void root();
  void back();
  void forward();
  bool can_back() const { return pos_ > 0; }
  bool can_forward() const { return pos_ + 1 < history_.size(); }

  // View and appearance changes re-derive the grid without a query unless the new mode needs fields the
  // snapshot lacks (values), in which case the node is re-queried.
  void set_view(const ViewState& v);
  const ViewState& view() const { return view_; }
  void set_appearance(const GridAppearance& a);
  const GridAppearance& appearance() const { return appearance_; }

  // ---- Read model (UI thread).
  const std::string& path() const;          // the requested path (the snapshot may still show the previous)
  const BrowserSnapshot* snapshot() const;  // nullptr before the first answer
  bool loading() const { return outstanding_ > 0; }
  const gs::api::Status& error() const { return error_; }  // last failed navigation (kOk otherwise)
  uint64_t queries_sent() const { return sent_; }

  // Called on the UI thread after the snapshot, loading flag, error or view changed.
  std::function<void()> on_changed;

  // Fields a query asks for under `mode` (strategy + reach; plus values / equity for value views).
  static uint32_t fields_for(ViewMode mode);

 private:
  struct Shared;  // state the query thread may touch (watermark, alive flag)
  void request(const std::string& path, bool with_values);
  GridOptions grid_options() const;
  void notify();

  UiPoster post_;
  std::shared_ptr<Shared> shared_;
  SolutionRef source_;
  std::vector<std::string> history_;
  size_t pos_ = 0;
  ViewState view_;
  GridAppearance appearance_;
  std::shared_ptr<const BrowserSnapshot> snapshot_;
  gs::api::Status error_;
  uint64_t next_epoch_ = 0, sent_ = 0;
  int outstanding_ = 0;
  std::unique_ptr<QueryWorker> worker_;  // last: destroyed (joined) first
};

// Parent of a canonical path ("-" for one step or the root).
std::string parent_path(const std::string& path);
std::string child_path(const std::string& path, const std::string& token);

}  // namespace gs::app
