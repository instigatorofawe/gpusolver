// E14's canonicalizer names (docs/design/e14_canon.md §2). The indexer itself moved to gs_poker as
// gpusolver/hand_indexer.hpp (namespace gs; docs/design/mc2.md §3); this header keeps gs::canon:: working for
// the canon library, spot_key v2 and their tests.
#pragma once

#include "gpusolver/hand_indexer.hpp"

namespace gs::canon {

using gs::CanonicalResult;
using gs::kMaxRounds;
using gs::RoundIndexer;
using gs::RoundSpec;

using gs::board_from_index;
using gs::board_indexer;
using gs::board_interchangeable_suits;
using gs::board_stabilizer;
using gs::canonicalize_board;
using gs::flop_indexer;
using gs::river_ordered_indexer;
using gs::river_unordered_indexer;
using gs::turn_ordered_indexer;
using gs::turn_unordered_indexer;

}  // namespace gs::canon
