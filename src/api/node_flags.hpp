// UA1 (docs/design/unified_app.md §3.2-§3.3, gui_contracts.md §4.15): the flop-root half of the node flags, shared
// by the preflop engines (src/mccfr_engine) and the nlhe_mccfr stub. Header only: no library dependency.
#pragma once

#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::api::detail {

// The reasons the app shows at a flop root that does not go on (unified_app.md §3.3).
inline const char* postflop_reason(PostflopState s) {
  switch (s) {
    case PostflopState::kMultiway: return "multiway: ends at equity";
    case PostflopState::kNoPostflop: return "this solution has no postflop";
    case PostflopState::kAbstractionMissing: return "abstraction missing";
    default: return "";
  }
}

inline void set_postflop(NodeFlags& f, PostflopState s) {
  f.postflop = s;
  f.postflop_available = s == PostflopState::kAvailable;
  f.postflop_reason = postflop_reason(s);
}

// A flop root's ChanceView: kAvailable offers the 52 cards (cards_per_deal 3); any other state offers none and
// says why (kNotFound, or kUnsupported for a missing abstraction, as navigating past the root answers).
inline void flop_chance(ChanceView& v, PostflopState s) {
  v.street = Street::kFlop;
  v.cards_per_deal = 3;
  v.postflop = s;
  v.postflop_reason = postflop_reason(s);
  v.cards.clear();
  const bool open = s == PostflopState::kAvailable;
  for (int c = 0; c < 52; ++c)
    v.cards.push_back(open ? CardOutcome{c, CardState::kDealt, c} : CardOutcome{c, CardState::kDead, -1});
  if (!open)
    v.status = {s == PostflopState::kAbstractionMissing ? Code::kUnsupported : Code::kNotFound, v.postflop_reason,
                v.path};
}

}  // namespace gs::api::detail
