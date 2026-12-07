// Deterministic board texture classification for 3-, 4- and 5-card boards.
// Definitions and score table: docs/design/e14_canon.md.
//
// Board-set textures (classify_texture / TextureInfo / TextureFlags) depend ONLY on the unordered
// set of board cards and are strictly invariant under BOTH suit permutation (S_4) and card order.
// Street-transition tags (classify_transitions / TransitionInfo / TransitionFlags) interpret
// board[0..2] as flop, board[3] as turn, and board[4] as river; they are invariant under suit
// permutation and flop-card order, and MUST be computed from an original street-ordered board,
// never from an unordered canonical board.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs::canon {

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

// Order-free board-set flags (invariant under suit permutation and card order).
enum TextureFlags : uint32_t {
  kTexFlushPossible     = 1u << 0,
  kTexFourToFlush       = 1u << 1,
  kTexFlushDrawPossible = 1u << 2,
  kTexStraightPossible  = 1u << 3,
  kTexFourToStraight    = 1u << 4,
  kTexStraightOnBoard   = 1u << 5
};

// Street-transition flags (depend on street order: flop = [0..2], turn = [3], river = [4]).
enum TransitionFlags : uint32_t {
  kTransTurnCompletesFlush  = 1u << 0,
  kTransTurnAddsFlushDraw   = 1u << 1,
  kTransTurnPairsBoard      = 1u << 2,
  kTransRiverCompletesFlush = 1u << 3,
  kTransRiverPairsBoard     = 1u << 4
};

struct TextureInfo {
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
  std::vector<std::string> tags;   // stable lowercase board-set tag strings for FilterSet / UI chips
};

struct TransitionInfo {
  uint32_t flags = 0;             // TransitionFlags bitmask (0 on 3-card flops)
  std::vector<std::string> tags;  // stable lowercase street-transition tag strings ("turn-*", "river-*")
};

// Classifies the unordered board-set texture of a 3-, 4-, or 5-card board. Strictly invariant under
// both suit permutation and card order. Throws std::invalid_argument on invalid board size,
// out-of-range card (>= 52), or duplicate card.
TextureInfo classify_texture(std::span<const Card> board);

// Classifies street-transition events (turn-*, river-*) for a street-ordered 3-, 4-, or 5-card
// board (board[0..2] = flop, board[3] = turn, board[4] = river). Must be called on an original
// street-ordered board, never on an unordered canonical board. Throws std::invalid_argument on
// invalid board size, out-of-range card (>= 52), or duplicate card.
TransitionInfo classify_transitions(std::span<const Card> ordered_board);

}  // namespace gs::canon
