// 1,755 canonical flop multiplicity weights.
#include "canon/flop_weights.hpp"

#include <stdexcept>
#include <string>

#include "canon/canonicalizer.hpp"

namespace gs::canon {

namespace {

std::array<uint8_t, kNumCanonicalFlops> build_flop_weights() {
  std::array<uint8_t, kNumCanonicalFlops> w{};
  const RoundIndexer& idx = flop_indexer();
  for (uint32_t i = 0; i < kNumCanonicalFlops; ++i) {
    w[i] = uint8_t(idx.unindex(i).multiplicity);
  }
  return w;
}

}  // namespace

const std::array<uint8_t, kNumCanonicalFlops>& flop_weights() {
  static const std::array<uint8_t, kNumCanonicalFlops> kWeights = build_flop_weights();
  return kWeights;
}

uint8_t flop_weight(uint32_t flop_index) {
  if (flop_index >= kNumCanonicalFlops) {
    throw std::out_of_range("flop_index " + std::to_string(flop_index) + " out of range [0, 1755)");
  }
  return flop_weights()[flop_index];
}

std::array<Card, 3> canonical_flop(uint32_t flop_index) {
  const CanonicalResult r = flop_indexer().unindex(flop_index);
  return {r.canonical[0], r.canonical[1], r.canonical[2]};
}

}  // namespace gs::canon
