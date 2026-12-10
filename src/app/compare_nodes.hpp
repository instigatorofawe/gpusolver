// C3' app core, U11: Compare Nodes (gui.md §2.11, ui_layout_plan.md §3.6): before / after comparison of a
// node's strategy and EVs (from a snapshot taken at Save and Close before applying locks, vs after applying
// or re-solving; also usable directly from the Node Locking window to compare Original vs Adjusted).
// Toolkit-free; pure C++ over gs::api and src/app.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class CompareMode : uint8_t {
  kStrategy = 0,      // side-by-side Before and After strategy grids
  kEv = 1,            // side-by-side Before and After EV heat maps
  kEvDiff = 2,        // diverging EV difference (After - Before) heat map
  kStrategyDiff = 3,  // max absolute strategy shift per class
};

struct CompareSeatDelta {
  std::string name;  // "OOP (BB)"
  std::string before_ev, after_ev, delta_ev;
  std::string before_eq, after_eq;
  bool positive = false, negative = false;
};

struct CompareActionDelta {
  std::string label;
  Rgb color;
  Rgb ink;
  std::string before_pct, after_pct, delta_pct;
  double before_freq = 0, after_freq = 0;
};

struct CompareComboDelta {
  std::string combo;      // "AsKs"
  std::string before_str; // "Bet 18 45% · Check 55%"
  std::string after_str;  // "Bet 18 80% · Check 20%"
  std::string before_ev;
  std::string after_ev;
  std::string delta_ev;
  double delta_val = 0;
  bool has_ev = false;
};

class CompareNodesModel {
 public:
  CompareNodesModel() = default;

  void set_nodes(const gs::api::NodeView& before, const gs::api::NodeView& after, std::string before_label,
                 std::string after_label);
  void update_after(const gs::api::NodeView& after, std::string after_label);
  bool valid() const { return valid_; }

  void set_mode(CompareMode m) { mode_ = m; }
  CompareMode mode() const { return mode_; }
  void set_seat(int seat) { seat_ = seat; }  // -1 = actor
  int seat() const { return seat_; }
  void set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format);

  const gs::api::NodeView& before() const { return before_; }
  const gs::api::NodeView& after() const { return after_; }
  const std::string& before_label() const { return before_label_; }
  const std::string& after_label() const { return after_label_; }
  std::string node_path() const { return valid_ ? before_.header.path : std::string(); }
  std::string heading() const;
  std::vector<std::string> seat_labels() const;

  GridModel before_grid() const;
  GridModel after_grid() const;
  GridModel diff_grid() const;
  HeatScale diff_scale() const;

  std::vector<CompareSeatDelta> seat_deltas() const;
  std::vector<CompareActionDelta> action_deltas() const;
  std::vector<CompareComboDelta> combo_deltas(int cls) const;

 private:
  int resolved_seat() const;
  bool valid_ = false;
  gs::api::NodeView before_, after_;
  gs::api::NodeView before_raw_;  // UA4: as given, to map again when the after node changes pot
  bool before_mapped_ = false;     // before_ is before_raw_'s two-seat form [OOP, IP] (seat_ is a row of it)
  void map_pair(const gs::api::NodeView& after);
  std::string before_label_ = "Before", after_label_ = "After";
  CompareMode mode_ = CompareMode::kStrategy;
  int seat_ = -1;
  ActionPalette palette_;
  BandOrder band_order_ = BandOrder::kAggressiveFirst;
  NumberFormat format_;
};

}  // namespace gs::app
