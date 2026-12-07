// spot_key v2 implementation (E14).
#include "spot/spot_key_v2.hpp"

#include <algorithm>

#include "canon/canonicalizer.hpp"
#include "gpusolver/combos.hpp"
#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

namespace {

std::array<uint8_t, 4> compose_perm(const std::array<uint8_t, 4>& outer,
                                    const std::array<uint8_t, 4>& inner) {
  return {outer[inner[0]], outer[inner[1]], outer[inner[2]], outer[inner[3]]};
}

bool range_pair_less(const Range& a0, const Range& a1, const Range& b0, const Range& b1) {
  const auto& wa0 = a0.weights();
  const auto& wb0 = b0.weights();
  if (wa0 != wb0) return std::lexicographical_compare(wa0.begin(), wa0.end(), wb0.begin(), wb0.end());
  const auto& wa1 = a1.weights();
  const auto& wb1 = b1.weights();
  return std::lexicographical_compare(wa1.begin(), wa1.end(), wb1.begin(), wb1.end());
}

}  // namespace

Range permute_range(const Range& range, const std::array<uint8_t, 4>& perm) {
  Range dst;
  for (int i = 0; i < kNumCombos; ++i) {
    const float w = range.weight(i);
    if (w != 0.f) {
      const Hole h = permute_suit(combo_hole(i), perm);
      dst.set_weight(combo_index(h), w);
    }
  }
  return dst;
}

SpotKeyV2Result spot_key_v2(const std::string& spot_json) {
  SpotKeyV2Result out;
  const CheckResult chk = check(spot_json);
  if (const api::Diagnostic* err = chk.first_error()) {
    out.status = {api::Code::kInvalidArgument, err->message, err->pointer};
    return out;
  }
  if (!chk.hu) {
    out.status = {api::Code::kInternal, "spot check succeeded without compiled HU spot", ""};
    return out;
  }

  const HuSpot& hu = *chk.hu;
  // Canonicalize the root board as an unordered set ([3], [4], or [5]): a spot starts at
  // start.street with all board cards dealt at the root (matches isomorphism.cpp root_board_size).
  const canon::CanonicalResult cb = canon::canonicalize_board(hu.board, /*ordered_streets=*/false);
  const auto stab = canon::board_stabilizer(cb.canonical, /*ordered_streets=*/false);

  // Minimize (OOP range, IP range) lexicographically over the canonical board's suit stabilizer
  // so that suit-specific range tokens on symmetric boards still get a unique canonical form.
  std::array<uint8_t, 4> best_perm = cb.suit_perm;
  Range best_r0 = permute_range(hu.ranges[0], best_perm);
  Range best_r1 = permute_range(hu.ranges[1], best_perm);

  for (size_t i = 1; i < stab.size(); ++i) {
    const auto cand_perm = compose_perm(stab[i], cb.suit_perm);
    Range cand_r0 = permute_range(hu.ranges[0], cand_perm);
    Range cand_r1 = permute_range(hu.ranges[1], cand_perm);
    if (range_pair_less(cand_r0, cand_r1, best_r0, best_r1)) {
      best_perm = cand_perm;
      best_r0 = std::move(cand_r0);
      best_r1 = std::move(cand_r1);
    }
  }

  json j = json::parse(chk.normalized_json);
  std::string bstr;
  bstr.reserve(cb.canonical.size() * 2);
  for (Card c : cb.canonical) bstr += card_string(c);
  j["start"]["board"] = bstr;
  j["ranges"][hu.seat_id[0]] = best_r0.to_string();
  j["ranges"][hu.seat_id[1]] = best_r1.to_string();

  out.canonical_json = canonical(j);
  out.spot_key = std::to_string(kSpotKeyV2Version) + ":" + sha256_hex(out.canonical_json).substr(0, 32);
  out.canonical_board = cb.canonical;
  out.suit_perm = best_perm;
  out.board_index = cb.index;
  return out;
}

}  // namespace gs::spot
