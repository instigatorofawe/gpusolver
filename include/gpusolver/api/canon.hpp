// gs::api canonicalization, 1,755-flop weights, board texture tags (E14) and spot key version 3 (MC0b).
// Stateless, cheap, callable from any thread; never blocks on a job. Every function is noexcept.
// Card indices follow include/gpusolver/cards.hpp: 0..51 = 4 * rank + suit (rank 0..12 = 2..A,
// suit 0..3 = c, d, h, s).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::api {

inline constexpr int32_t kNumCanonicalFlops = 1755;
inline constexpr int32_t kNumRawFlops = 22100;
inline constexpr int32_t kSpotKeyV3 = 3;  // the spot key version (gs.spot/2, spot_v2.md §7)

// ---------------------------------------------------------------------------
// Waugh-style board canonicalizer (Kevin Waugh, 2013)
// ---------------------------------------------------------------------------

// How a 4- or 5-card board's cards are grouped into rounds for suit isomorphism:
//  * kUnordered treats all N cards as one round ([3], [4], [5]) -- matches root-board symmetry.
//  * kOrderedStreets keeps flop|turn ([3, 1]) and flop|turn|river ([3, 1, 1]) distinct.
// For 3-card flops both modes are identical (1,755 classes).
enum class BoardOrder : uint8_t { kUnordered, kOrderedStreets };

struct CanonicalBoard {
  Status status;
  I32Vec canonical;                    // canonical card indices (descending within each round)
  std::array<uint8_t, 4> suit_perm{};  // perm[old_suit] = canonical_suit
  uint64_t index = 0;                  // dense index in [0, board_class_count(...))
  uint32_t multiplicity = 0;           // raw boards in this equivalence class
};

// Canonicalizes a 3-, 4- or 5-card board under suit permutation.
CanonicalBoard canonicalize_board(const I32Vec& board,
                                  BoardOrder order = BoardOrder::kUnordered) noexcept;

// Dense index of a 3-, 4- or 5-card board, or nullopt on invalid input.
std::optional<uint64_t> board_index(const I32Vec& board,
                                    BoardOrder order = BoardOrder::kUnordered) noexcept;

// Inverse of board_index: returns the canonical board for dense `index` of a `num_cards`-card board (3..5).
CanonicalBoard board_from_index(int32_t num_cards, uint64_t index,
                                BoardOrder order = BoardOrder::kUnordered) noexcept;

// Total number of canonical equivalence classes for `num_cards` in {3, 4, 5}, or 0 on invalid input.
uint64_t board_class_count(int32_t num_cards,
                           BoardOrder order = BoardOrder::kUnordered) noexcept;

// ---------------------------------------------------------------------------
// 1,755-flop multiplicity weights (for 1,755-flop aggregate reports)
// ---------------------------------------------------------------------------

struct FlopWeights {
  Status status;
  I32Vec weights;  // 1,755 raw-flop multiplicity weights (canonical flop order 0..1754); sums to 22,100
};

// Returns the 1,755 raw-flop multiplicity weights (in canonical flop index order 0..1754); sums to 22,100.
FlopWeights flop_weights() noexcept;

// Multiplicity weight for a single canonical flop index in [0, 1755), or 0 if out of range.
int32_t flop_weight(int32_t flop_index) noexcept;

// ---------------------------------------------------------------------------
// Board texture tags (board-set tags vs street-transition tags)
// ---------------------------------------------------------------------------

enum class Suitedness : uint8_t {
  kRainbow,       // max suit count == 1 (flop 1-1-1; turn 1-1-1-1)
  kTwoTone,       // max suit count == 2, single 2-card suit (flop 2-1; turn 2-1-1; river 2-1-1-1)
  kDoubleSuited,  // two 2-card suits (turn 2-2; river 2-2-1)
  kThreeFlush,    // max suit count == 3 on turn (3-1) or river (3-2, 3-1-1)
  kFourFlush,     // max suit count == 4 on river (4-1)
  kMonotone       // all board cards share one suit (flop 3; turn 4; river 5)
};

enum class Pairedness : uint8_t {
  kUnpaired,
  kPaired,
  kTwoPair,
  kTrips,
  kFullHouse,
  kQuads
};

enum class Connectedness : uint8_t {
  kDisconnected,
  kSemiConnected,
  kConnected,
  kHighlyConnected
};

enum class HighCardClass : uint8_t {
  kAceHigh,
  kKingHigh,
  kQueenHigh,
  kJackHigh,
  kTenHigh,
  kLow  // 9-high and below
};

enum class Wetness : uint8_t {
  kDry,
  kMedium,
  kWet
};

// Order-free board-set flags for BoardTexture::flags (unscoped bit flags, matching Fields in types.hpp).
// Strictly invariant under both suit permutation and card order.
enum TextureFlags : uint32_t {
  kTexFlushPossible     = 1u << 0,
  kTexFourToFlush       = 1u << 1,
  kTexFlushDrawPossible = 1u << 2,
  kTexStraightPossible  = 1u << 3,
  kTexFourToStraight    = 1u << 4,
  kTexStraightOnBoard   = 1u << 5
};

// Street-transition flags for BoardTransitions::flags (depend on street order:
// flop = board[0..2], turn = board[3], river = board[4]).
enum TransitionFlags : uint32_t {
  kTransTurnCompletesFlush  = 1u << 0,
  kTransTurnAddsFlushDraw   = 1u << 1,
  kTransTurnPairsBoard      = 1u << 2,
  kTransRiverCompletesFlush = 1u << 3,
  kTransRiverPairsBoard     = 1u << 4
};

struct BoardTexture {
  Status status;
  Suitedness suitedness = Suitedness::kRainbow;
  Pairedness pairedness = Pairedness::kUnpaired;
  Connectedness connectedness = Connectedness::kDisconnected;
  HighCardClass high_card = HighCardClass::kLow;
  Wetness wetness = Wetness::kDry;
  uint8_t high_rank = 0;           // 0 = 2 ... 12 = A
  uint8_t broadway_count = 0;      // distinct ranks in {T, J, Q, K, A}
  int8_t min_gap = -1;             // min gap between two distinct board ranks (Ace high/low); -1 if < 2 ranks
  int8_t total_gap = -1;           // min (hi - lo - 2) over 3 distinct ranks (Ace high/low); -1 if < 3 ranks
  uint8_t straight_windows_3 = 0;  // 5-card straight windows with >= 3 distinct board ranks
  uint8_t straight_windows_2 = 0;  // 5-card straight windows with == 2 distinct board ranks
  uint32_t flags = 0;              // TextureFlags bitmask (board-set flags only)
  int32_t wetness_score = 0;       // S + C + P integer score driving `wetness`
  StringVec tags;                  // stable lowercase board-set tag strings for FilterSet / UI chips
};

struct BoardTransitions {
  Status status;
  uint32_t flags = 0;  // TransitionFlags bitmask (0 on 3-card flops)
  StringVec tags;      // stable lowercase street-transition tag strings ("turn-*", "river-*")
};

// Computes deterministic board-set texture tags for a 3-, 4- or 5-card board.
// Strictly invariant under BOTH suit permutation and card order: produces identical results on a
// raw board and its canonical form (safe to cache next to the spot key).
BoardTexture board_texture(const I32Vec& board) noexcept;

// Computes street-transition tags ("turn-*", "river-*") interpreting ordered_board[0..2] as flop,
// ordered_board[3] as turn, and ordered_board[4] as river (empty on 3-card flops).
// Invariant under suit permutation and flop-card order, NOT arbitrary card order.
// IMPORTANT: transition tags MUST be computed from the original street-ordered board, never from a
// canonical board (canonicalize_board with kUnordered and spot_key_v3 sort all cards descending and
// destroy street order).
BoardTransitions board_transitions(const I32Vec& ordered_board) noexcept;

// ---------------------------------------------------------------------------
// spot key version 3 (canonical-board spot key of a postflop-rooted gs.spot/2; pure function for index rescans)
// ---------------------------------------------------------------------------

struct SpotKeyV3 {
  Status status;                       // kFormat for a gs.spot/1 (no longer supported), else check_spot's error
  std::string spot_key;                // "3:<32 lowercase hex digits>"
  std::string canonical_json;          // normalized gs.spot/2 with canonical board & permuted live ranges
  I32Vec canonical_board;              // canonical board card indices
  std::array<uint8_t, 4> suit_perm{};  // perm[old_suit] = canonical_suit applied to board and ranges
  uint64_t board_index = 0;            // dense canonical board index (BoardOrder::kUnordered)
};

// Computes spot key version 3 for a gs.spot/2 or gs.spotdoc/2 JSON string (the same key check_spot returns).
// Engine options are excluded.
SpotKeyV3 spot_key_v3(const std::string& spot_json) noexcept;

}  // namespace gs::api
