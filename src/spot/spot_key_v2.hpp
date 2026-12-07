// spot_key v2 (E14): canonical-board spot key for index rescans (docs/design/gui.md §4 E14, D36).
//
// Pure, deterministic function from any valid gs.spot/1 or gs.spotdoc/1 JSON string to its v2 key
// ("2:<32 lowercase hex digits>"):
//  1. Normalizes the spot via gs::spot::check() (identical to v1; engine options and spotdoc
//     envelope are excluded).
//  2. Strips combos dead on the board from both ranges so dead blockers never affect the key or
//     stabilizer tie-breaking (e.g. AA vs AhAd,AhAc,AdAc on AsKd2c yield the same v2 key).
//  3. Canonicalizes the root board under suit permutation (Waugh unordered board [3]/[4]/[5]).
//  4. Permutes both seats' live ranges by the suit permutation, breaking ties across the board's
//     suit stabilizer G_{B*} by taking the lexicographically smallest (OOP weights, IP weights)
//     pair so that spots with suit-specific range tokens on symmetric boards (two-tone, monotone,
//     paired, trips, quads) still yield identical v2 keys iff the (board, ranges) pairs are
//     suit-isomorphic.
//  5. Orders all seat-indexed arrays (players, start.in_hand, tree.sizes.<street>) canonically by
//     role (OOP first, IP second) regardless of input order, replaces start.board and ranges,
//     serializes with canonical(), and computes "2:" + first 32 hex chars of SHA-256.
//
// spot_key v1 (src/spot/canonical.cpp, src/spot/spot.cpp) is untouched.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"

namespace gs::spot {

inline constexpr int kSpotKeyV2Version = 2;

// Applies a suit permutation (perm[old_suit] = new_suit) to every combo of a Range.
Range permute_range(const Range& range, const std::array<uint8_t, 4>& perm);

struct SpotKeyV2Result {
  api::Status status;
  std::string spot_key;                  // "2:<32 lowercase hex digits>" when status.ok()
  std::string canonical_json;            // normalized gs.spot/1 with canonical board & permuted ranges
  std::vector<Card> canonical_board;     // canonical board cards (descending by Card index)
  std::array<uint8_t, 4> suit_perm{0, 1, 2, 3};  // perm[old_suit] = canonical_suit
  uint64_t board_index = 0;              // dense Waugh index of canonical_board (unordered)
};

// Pure function intended for Store index rescans and gs::api::spot_key_v2().
SpotKeyV2Result spot_key_v2(const std::string& spot_json);

}  // namespace gs::spot
