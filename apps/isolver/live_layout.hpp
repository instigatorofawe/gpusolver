// UA6 (docs/design/ua6.md; unified_app.md §3.9): the window side of the live fields. LiveLayout (ui/components/
// live_text.slint) holds the templates the live boxes measure (pushed per window: the metric's depends on the
// engine) and, for the gate, the probes of the live areas: each writes its window rectangle into
// LiveLayout.probes[slot] (the slots below; the .slint files write the same numbers).
#pragma once

#include <string>
#include <string_view>

#include "app.h"

namespace isolver {

namespace live_slot {
enum : int {
  // The status bar (chrome/status_bar.slint).
  kStatusMessage = 0, kStatusReadout = 1, kStatusSpark = 2, kStatusGo = 3, kStatusStop = 4, kStatusBusy = 5,
  kStatusProfile = 6, kStatusIteration = 7, kStatusMetric = 8, kStatusElapsed = 9, kStatusState = 10,
  kStatusFirst = 0, kStatusLast = 10,
  // The heads-up tree tab (tree_tab.slint).
  kTreeLeft = 20, kTreeCentre = 21, kTreeRight = 22, kTreePhaseText = 23, kTreeExploit = 24,
  kTreeExploitDetail = 25, kTreeSpark = 26, kTreeLog = 27,
  kTreeStats0 = 30,  // + Run details row (< 16)
  kTreeFirst = 20, kTreeLast = 45,
  // The preflop tab (preflop_tab.slint).
  kPfLeft = 50, kPfCentre = 51, kPfRight = 52, kPfPhaseText = 53, kPfMetric = 54, kPfMetricDetail = 55,
  kPfSpark = 56, kPfLog = 57,
  kPfLock0 = 60,   // + Node locks row (< 8)
  kPfStats0 = 70,  // + Run details row (< 16)
  kPfTree0 = 88,   // + tree row (< 6)
  kPfFirst = 50, kPfLast = 93,
  kCount = 96,
};
}  // namespace live_slot

struct LiveProbeRect {
  float x = 0, y = 0, w = 0, h = 0;
  bool elided = false;   // the probed text does not show whole (LiveText, LiveLines)
  bool wrapped = false;  // a LiveLines' text takes more than one line
  bool valid() const { return w > 0 && h > 0; }
};
LiveProbeRect live_probe(const LiveLayout& g, int slot);
// Empties every slot and bumps probe-epoch: each probe still in the window reports again (on the event loop's
// next turn), so a slot left empty afterwards is a probe that went away (the gate's "appeared or gone" check).
void clear_live_probes(const LiveLayout& g);

// Sizes the probes (and turns them on for the gate, e2e and perf runs: tree_probes_enabled()).
void init_live_layout(const LiveLayout& g);
// The templates of a window whose job runs `engine_id` (gs::app::live).
void push_live_templates(const LiveLayout& g, std::string_view engine_id);

}  // namespace isolver
