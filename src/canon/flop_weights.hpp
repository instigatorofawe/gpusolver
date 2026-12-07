// 1,755 canonical flop multiplicity weights (sum = 22,100 = C(52, 3)) for aggregate flop reports.
#pragma once

#include <array>
#include <cstdint>

#include "gpusolver/cards.hpp"

namespace gs::canon {

inline constexpr uint32_t kNumCanonicalFlops = 1755;
inline constexpr uint32_t kNumRawFlops = 22100;

// Returns the 1,755-entry weight table indexed by dense canonical flop index [0, 1755).
// Each weight is 4, 12, or 24; the sum across all 1,755 entries is exactly 22,100.
const std::array<uint8_t, kNumCanonicalFlops>& flop_weights();

// Weight of a single canonical flop index in [0, 1755); throws std::out_of_range otherwise.
uint8_t flop_weight(uint32_t flop_index);

// Canonical 3-card flop (sorted descending by Card index) for dense flop_index in [0, 1755).
std::array<Card, 3> canonical_flop(uint32_t flop_index);

}  // namespace gs::canon
