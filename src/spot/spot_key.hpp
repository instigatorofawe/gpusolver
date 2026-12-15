// spot_key version 3 (gs.spot/2; docs/design/spot_v2.md §7, D36): the canonical-board key of the index.
//
// Pure, deterministic function from a checked postflop-rooted gs.spot/2 to its key ("3:<32 lowercase hex
// digits>"):
//  1. The normalized spot of gs::spot::check() (engine options and the gs.spotdoc/2 envelope excluded).
//  2. Combos dead on the board are stripped from both ranges, so dead blockers never affect the key or the
//     stabilizer tie-break (AA vs AhAd,AhAc,AdAc on AsKd2c give the same key).
//  3. The root board is canonicalized under suit permutation (E14: Waugh unordered board [3]/[4]/[5]).
//  4. Both seats' live ranges are permuted by that suit permutation; ties across the canonical board's suit
//     stabilizer are broken by the lexicographically smallest (seat 0 weights, seat 1 weights) pair, so spots
//     with suit-specific range tokens on symmetric boards (two-tone, monotone, paired, trips, quads) get the
//     same key iff the (board, ranges) pairs are suit-isomorphic.
//  5. start.board and seats[].range are replaced, the result serialized with canonical() and the key is
//     "3:" + the first 32 hex digits of its SHA-256.
// A PLO spot (game.variant plo4 / plo5 / plo6) is keyed by its normalized text as is, without steps 2-4
// (PL4b; canonicalizing K-card ranges is PL5's). Seats need no reordering: gs.spot/2 lists them in postflop
// action order (spot_v2.md §3). Versions 1 and 2 (gs.spot/1's normalized hash and E14's canonical-board key)
// went away with gs.spot/1 (MC0b).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"

namespace gs::spot {

struct HuSpot;
struct MultiwaySpot;

inline constexpr int kSpotKeyVersion = 3;

// Applies a suit permutation (perm[old_suit] = new_suit) to every combo of a Range.
Range permute_range(const Range& range, const std::array<uint8_t, 4>& perm);

struct SpotKeyResult {
  api::Status status;
  std::string spot_key;                          // "3:<32 lowercase hex digits>" when status.ok()
  std::string canonical_json;                    // normalized gs.spot/2, canonical board, permuted live ranges
  std::vector<Card> canonical_board;             // canonical board cards (descending by Card index)
  std::array<uint8_t, 4> suit_perm{0, 1, 2, 3};  // perm[old_suit] = canonical_suit
  uint64_t board_index = 0;                      // dense Waugh index of canonical_board (unordered)
};

// The key of a spot check() accepted: its compiled HU spot and normalized JSON.
SpotKeyResult spot_key_of(const HuSpot& hu, const std::string& normalized_json);
// The suit-canonical key of a 3-seat postflop spot check_multiway() accepted.
SpotKeyResult spot_key_of(const MultiwaySpot& mw, const std::string& normalized_json);
// check() + spot_key_of() for any gs.spot/2 or gs.spotdoc/2 text (gs::api::spot_key_v3, Store rescans).
SpotKeyResult spot_key(const std::string& spot_json);

// TR2 (docs/design/trainer.md §7.2): board-free family key ("3f:<32 lowercase hex digits>") computed from
// normalized gs.spot/2 JSON before dead-combo stripping, canonicalizing NLHE seat ranges across S_4.
std::string spot_family_key(const std::string& spot_json, api::Status& out);

}  // namespace gs::spot
