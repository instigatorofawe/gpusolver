// Node locking for nlhe_mccfr (MC18; docs/design/mc18.md, gui_contracts.md §4.13): a gs.locks/1 document checked
// against the preflop tree and turned into the trainer's infoset locks.
//
// The preflop engine solves hand classes: its infoset at a decision is (node, the actor's class of 169), the
// suit-isomorphism orbits of the 1,326 combos with no board. A lock is therefore a class lock. A document gives
// 1,326 combos per action, as for the heads-up engine; a class is locked when its combos are, and its row is
// theirs. Per-combo documents are accepted where the contract's isomorphism rule allows (E10b case 3, here with
// the class as the orbit): within each class the combos in the actor's range must be all locked or all unlocked,
// and their normalized rows may differ by at most kClassTolerance per action (a row copied from a node view
// passes). Accepted rows are made exactly class-symmetric (averaged in double over the class, renormalized in
// float: E10b's symmetrization), and the largest change is reported per lock in max_symmetry_adjustment. A class
// that is not symmetric is a conflict (LockConflict with the class named) refused under both "reject" and
// "apply_to_class", without a rebuild offer: there is no build without the classes.
//
// Paths are preflop decision nodes (canonical paths, with optional "seat:" prefixes, or isolver:// links). A path
// into a blueprint's postflop is refused (kUnsupported: bucket nodes are not lockable in v1); all_runouts changes
// nothing preflop (there are no deal steps). "lock": false entries write their classes into the trainer's tables
// once (E10b; Engine::set_strategy). Later entries override earlier ones per node and class.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/trainer.hpp"

namespace gs::mccfr_engine {

// The largest difference allowed between a combo's normalized row and another combo's of the same class.
inline constexpr double kClassTolerance = 0.05;

// A lock path resolved by the backend.
struct LockTarget {
  api::Status status;               // not ok: the path does not name a lockable node (code, message)
  int32_t node = -1;                // preflop node id (= public node id = trainer node)
  int actor = -1;                   // seat
  std::vector<std::string> actions; // the node's action tokens
  std::string path;                 // canonical
};
using LockResolver = std::function<LockTarget(const std::string& path)>;

struct PreflopLockPlan {
  api::LockResult result;                 // status, counts, errors, conflicts, max_symmetry_adjustment
  std::vector<mccfr::InfosetLock> locks;  // lock: true, per (node, class), after overrides
  std::vector<mccfr::InfosetLock> writes; // lock: false, per (node, class), after overrides
  std::string persistent_json;            // the lock: true entries, normalized ("" = none): get_locks(), saves
};

// Checks a document. `weights[s]` = seat s's initial combo weights (a combo of weight 0 is out of range).
// result.status is not ok when the document has errors or class conflicts; nothing is applied here.
PreflopLockPlan plan_preflop_locks(const std::string& doc, const LockResolver& resolve,
                                   std::span<const std::array<float, kNumCombos>> weights);

}  // namespace gs::mccfr_engine
