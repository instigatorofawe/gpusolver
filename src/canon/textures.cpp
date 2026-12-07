// Board texture classification implementation (E14).
#include "canon/textures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"

namespace gs::canon {

namespace {

// The 10 five-card straight windows over ranks 0..12 (2..A): A2345, 23456, ..., TJQKA.
constexpr std::array<uint16_t, 10> kStraightWindows = {
    uint16_t((1u << 12) | 0x0Fu),  // A-2-3-4-5
    uint16_t(0x1Fu << 0),          // 2-3-4-5-6
    uint16_t(0x1Fu << 1),          // 3-4-5-6-7
    uint16_t(0x1Fu << 2),          // 4-5-6-7-8
    uint16_t(0x1Fu << 3),          // 5-6-7-8-9
    uint16_t(0x1Fu << 4),          // 6-7-8-9-T
    uint16_t(0x1Fu << 5),          // 7-8-9-T-J
    uint16_t(0x1Fu << 6),          // 8-9-T-J-Q
    uint16_t(0x1Fu << 7),          // 9-T-J-Q-K
    uint16_t(0x1Fu << 8),          // T-J-Q-K-A
};

const char* suitedness_tag(Suitedness s) {
  switch (s) {
    case Suitedness::kRainbow: return "rainbow";
    case Suitedness::kTwoTone: return "two-tone";
    case Suitedness::kDoubleSuited: return "double-suited";
    case Suitedness::kThreeFlush: return "three-flush";
    case Suitedness::kFourFlush: return "four-flush";
    case Suitedness::kMonotone: return "monotone";
  }
  return "";
}

const char* pairedness_tag(Pairedness p) {
  switch (p) {
    case Pairedness::kUnpaired: return "unpaired";
    case Pairedness::kPaired: return "paired";
    case Pairedness::kTwoPair: return "two-pair";
    case Pairedness::kTrips: return "trips";
    case Pairedness::kFullHouse: return "full-house";
    case Pairedness::kQuads: return "quads";
  }
  return "";
}

const char* connectedness_tag(Connectedness c) {
  switch (c) {
    case Connectedness::kDisconnected: return "disconnected";
    case Connectedness::kSemiConnected: return "semi-connected";
    case Connectedness::kConnected: return "connected";
    case Connectedness::kHighlyConnected: return "highly-connected";
  }
  return "";
}

const char* high_card_tag(HighCardClass h) {
  switch (h) {
    case HighCardClass::kAceHigh: return "a-high";
    case HighCardClass::kKingHigh: return "k-high";
    case HighCardClass::kQueenHigh: return "q-high";
    case HighCardClass::kJackHigh: return "j-high";
    case HighCardClass::kTenHigh: return "t-high";
    case HighCardClass::kLow: return "low";
  }
  return "";
}

const char* wetness_tag(Wetness w) {
  switch (w) {
    case Wetness::kDry: return "dry";
    case Wetness::kMedium: return "medium";
    case Wetness::kWet: return "wet";
  }
  return "";
}

void validate_board(std::span<const Card> board) {
  const size_t n = board.size();
  if (n < 3 || n > 5) {
    throw std::invalid_argument("board must have 3, 4, or 5 cards (got " + std::to_string(n) + ")");
  }
  CardMask seen = 0;
  for (Card c : board) {
    if (c >= kNumCards) throw std::invalid_argument("card index out of range (>= 52)");
    if (has_card(seen, c)) throw std::invalid_argument("duplicate card on board");
    seen |= card_bit(c);
  }
}

}  // namespace

TextureInfo classify_texture(std::span<const Card> board) {
  validate_board(board);
  const size_t n = board.size();
  std::array<uint8_t, 4> suit_cnt{};
  std::array<uint8_t, 13> rank_cnt{};
  uint16_t rank_mask = 0;

  for (Card c : board) {
    ++suit_cnt[size_t(suit_of(c))];
    ++rank_cnt[size_t(rank_of(c))];
    rank_mask |= uint16_t(1u << rank_of(c));
  }

  TextureInfo out;

  // ---- Suitedness ----
  std::array<uint8_t, 4> sc = suit_cnt;
  std::sort(sc.begin(), sc.end(), std::greater<uint8_t>{});
  if (sc[0] == n) {
    out.suitedness = Suitedness::kMonotone;
  } else if (sc[0] == 4) {
    out.suitedness = Suitedness::kFourFlush;
  } else if (sc[0] == 3) {
    out.suitedness = Suitedness::kThreeFlush;
  } else if (sc[0] == 2 && sc[1] == 2) {
    out.suitedness = Suitedness::kDoubleSuited;
  } else if (sc[0] == 2) {
    out.suitedness = Suitedness::kTwoTone;
  } else {
    out.suitedness = Suitedness::kRainbow;
  }

  if (sc[0] >= 3) out.flags |= kTexFlushPossible;
  if (sc[0] >= 4) out.flags |= kTexFourToFlush;
  if (n < 5 && sc[0] >= 2) out.flags |= kTexFlushDrawPossible;

  // ---- Pairedness ----
  std::array<uint8_t, 13> rc = rank_cnt;
  std::sort(rc.begin(), rc.end(), std::greater<uint8_t>{});
  if (rc[0] == 4) {
    out.pairedness = Pairedness::kQuads;
  } else if (rc[0] == 3 && rc[1] == 2) {
    out.pairedness = Pairedness::kFullHouse;
  } else if (rc[0] == 3) {
    out.pairedness = Pairedness::kTrips;
  } else if (rc[0] == 2 && rc[1] == 2) {
    out.pairedness = Pairedness::kTwoPair;
  } else if (rc[0] == 2) {
    out.pairedness = Pairedness::kPaired;
  } else {
    out.pairedness = Pairedness::kUnpaired;
  }

  // ---- High card & broadway count ----
  out.high_rank = uint8_t(31 - std::countl_zero(uint32_t(rank_mask)));
  out.broadway_count = uint8_t(std::popcount(uint32_t(rank_mask & 0x1F00u)));
  switch (out.high_rank) {
    case 12: out.high_card = HighCardClass::kAceHigh; break;
    case 11: out.high_card = HighCardClass::kKingHigh; break;
    case 10: out.high_card = HighCardClass::kQueenHigh; break;
    case 9:  out.high_card = HighCardClass::kJackHigh; break;
    case 8:  out.high_card = HighCardClass::kTenHigh; break;
    default: out.high_card = HighCardClass::kLow; break;
  }

  // ---- Connectedness (straight windows + Ace high/low gaps) ----
  uint8_t w3 = 0, w2 = 0, w4 = 0, w5 = 0;
  for (uint16_t win : kStraightWindows) {
    const int hit = std::popcount(uint32_t(rank_mask & win));
    if (hit >= 3) ++w3;
    if (hit == 2) ++w2;
    if (hit >= 4) ++w4;
    if (hit == 5) ++w5;
  }
  out.straight_windows_3 = w3;
  out.straight_windows_2 = w2;
  if (w3 > 0) out.flags |= kTexStraightPossible;
  if (w4 > 0) out.flags |= kTexFourToStraight;
  if (w5 > 0) out.flags |= kTexStraightOnBoard;

  // Gaps on extended axis: A_low = 0, 2 = 1, ..., K = 12, A_high = 13.
  const int num_distinct = std::popcount(uint32_t(rank_mask));
  std::array<int, 6> ext{};
  int ext_n = 0;
  if ((rank_mask >> 12) & 1u) ext[size_t(ext_n++)] = 0;
  for (int r = 0; r < 13; ++r) {
    if ((rank_mask >> r) & 1u) ext[size_t(ext_n++)] = r + 1;
  }
  if (num_distinct >= 2) {
    int mg = 100;
    for (int i = 0; i + 1 < ext_n; ++i) {
      mg = std::min(mg, ext[size_t(i + 1)] - ext[size_t(i)] - 1);
    }
    out.min_gap = int8_t(mg);
  }
  if (num_distinct >= 3) {
    int tg = 100;
    for (int i = 0; i + 2 < ext_n; ++i) {
      tg = std::min(tg, ext[size_t(i + 2)] - ext[size_t(i)] - 2);
    }
    out.total_gap = int8_t(tg);
  }

  if (w3 >= 2 || w4 > 0) {
    out.connectedness = Connectedness::kHighlyConnected;
  } else if (w3 == 1) {
    out.connectedness = Connectedness::kConnected;
  } else if (w2 >= 2) {
    out.connectedness = Connectedness::kSemiConnected;
  } else {
    out.connectedness = Connectedness::kDisconnected;
  }

  // ---- Wetness score S + C + P ----
  int s_pts = 0;
  if (sc[0] >= 4) {
    s_pts = 3;
  } else if (sc[0] == 3) {
    s_pts = 2;
  } else if (n < 5 && sc[0] == 2 && sc[1] == 2) {
    s_pts = 2;
  } else if (n < 5 && sc[0] == 2) {
    s_pts = 1;
  }

  int c_pts = 0;
  switch (out.connectedness) {
    case Connectedness::kDisconnected: c_pts = 0; break;
    case Connectedness::kSemiConnected: c_pts = 1; break;
    case Connectedness::kConnected: c_pts = 2; break;
    case Connectedness::kHighlyConnected: c_pts = 3; break;
  }

  int p_pts = 0;
  switch (out.pairedness) {
    case Pairedness::kUnpaired: p_pts = 0; break;
    case Pairedness::kPaired: p_pts = -1; break;
    case Pairedness::kTwoPair:
    case Pairedness::kTrips:
    case Pairedness::kFullHouse:
    case Pairedness::kQuads: p_pts = -2; break;
  }

  out.wetness_score = s_pts + c_pts + p_pts;
  if (out.wetness_score <= 0) {
    out.wetness = Wetness::kDry;
  } else if (out.wetness_score <= 2) {
    out.wetness = Wetness::kMedium;
  } else {
    out.wetness = Wetness::kWet;
  }

  // ---- Stable lowercase board-set tag strings ----
  out.tags.reserve(11);
  out.tags.emplace_back(suitedness_tag(out.suitedness));
  out.tags.emplace_back(pairedness_tag(out.pairedness));
  out.tags.emplace_back(connectedness_tag(out.connectedness));
  out.tags.emplace_back(high_card_tag(out.high_card));
  out.tags.emplace_back(wetness_tag(out.wetness));
  if (out.flags & kTexFlushPossible) out.tags.emplace_back("flush-possible");
  if (out.flags & kTexFourToFlush) out.tags.emplace_back("four-to-flush");
  if (out.flags & kTexFlushDrawPossible) out.tags.emplace_back("flush-draw");
  if (out.flags & kTexStraightPossible) out.tags.emplace_back("straight-possible");
  if (out.flags & kTexFourToStraight) out.tags.emplace_back("four-to-straight");
  if (out.flags & kTexStraightOnBoard) out.tags.emplace_back("straight-on-board");

  return out;
}

TransitionInfo classify_transitions(std::span<const Card> ordered_board) {
  validate_board(ordered_board);
  TransitionInfo out;
  const size_t n = ordered_board.size();
  if (n < 4) return out;

  std::array<uint8_t, 4> flop_sc{};
  uint16_t flop_rm = 0;
  for (int i = 0; i < 3; ++i) {
    ++flop_sc[size_t(suit_of(ordered_board[size_t(i)]))];
    flop_rm |= uint16_t(1u << rank_of(ordered_board[size_t(i)]));
  }
  const int ts = suit_of(ordered_board[3]);
  const int tr = rank_of(ordered_board[3]);
  if (flop_sc[size_t(ts)] == 2) out.flags |= kTransTurnCompletesFlush;
  if (flop_sc[size_t(ts)] == 1) out.flags |= kTransTurnAddsFlushDraw;
  if ((flop_rm >> tr) & 1u) out.flags |= kTransTurnPairsBoard;

  if (n == 5) {
    std::array<uint8_t, 4> turn_sc = flop_sc;
    ++turn_sc[size_t(ts)];
    const uint16_t turn_rm = uint16_t(flop_rm | (1u << tr));
    const int rs = suit_of(ordered_board[4]);
    const int rr = rank_of(ordered_board[4]);
    if (turn_sc[size_t(rs)] == 2) out.flags |= kTransRiverCompletesFlush;
    if ((turn_rm >> rr) & 1u) out.flags |= kTransRiverPairsBoard;
  }

  out.tags.reserve(5);
  if (out.flags & kTransTurnCompletesFlush) out.tags.emplace_back("turn-completes-flush");
  if (out.flags & kTransTurnAddsFlushDraw) out.tags.emplace_back("turn-adds-flush-draw");
  if (out.flags & kTransTurnPairsBoard) out.tags.emplace_back("turn-pairs-board");
  if (out.flags & kTransRiverCompletesFlush) out.tags.emplace_back("river-completes-flush");
  if (out.flags & kTransRiverPairsBoard) out.tags.emplace_back("river-pairs-board");
  return out;
}

}  // namespace gs::canon
