// UA7: the build control of the calling thread (include/gpusolver/abs/control.hpp).
#include "gpusolver/abs/control.hpp"

namespace gs::cardabs {

namespace {
thread_local const BuildControl* tl_control = nullptr;
thread_local int32_t tl_kmeans_base = -1;
}  // namespace

const char* build_phase_name(BuildPhase p) {
  switch (p) {
    case BuildPhase::kRiverStrength: return "river hand strength";
    case BuildPhase::kOchs: return "opponent clusters";
    case BuildPhase::kRiverFeatures: return "river features";
    case BuildPhase::kRiverInit: return "river k-means++";
    case BuildPhase::kRiverLloyd: return "river k-means";
    case BuildPhase::kRiverAssign: return "river assignment";
    case BuildPhase::kTurnFeatures: return "turn features";
    case BuildPhase::kFlopFeatures: return "flop features";
    case BuildPhase::kChecks: return "checks";
    case BuildPhase::kTurnInit: return "turn k-means++";
    case BuildPhase::kTurnLloyd: return "turn k-means";
    case BuildPhase::kTurnAssign: return "turn assignment";
    case BuildPhase::kFlopInit: return "flop k-means++";
    case BuildPhase::kFlopLloyd: return "flop k-means";
    case BuildPhase::kFlopAssign: return "flop assignment";
    case BuildPhase::kWrite: return "writing the file";
    case BuildPhase::kCount: break;
  }
  return "";
}

ControlScope::ControlScope(const BuildControl* control, BuildPhase kmeans_base)
    : prev_control_(tl_control), prev_base_(tl_kmeans_base) {
  tl_control = control;
  const bool base = kmeans_base == BuildPhase::kRiverInit || kmeans_base == BuildPhase::kTurnInit ||
                    kmeans_base == BuildPhase::kFlopInit;
  tl_kmeans_base = base ? int32_t(kmeans_base) : -1;
}

ControlScope::~ControlScope() {
  tl_control = prev_control_;
  tl_kmeans_base = prev_base_;
}

const BuildControl* current_control() { return tl_control; }
int32_t current_kmeans_base() { return tl_kmeans_base; }

}  // namespace gs::cardabs
