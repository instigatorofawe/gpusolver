// gs::api noexcept facade implementation for include/gpusolver/api/canon.hpp (E14).
#include "gpusolver/api/canon.hpp"

#include <new>
#include <stdexcept>
#include <vector>

#include "canon/canonicalizer.hpp"
#include "canon/flop_weights.hpp"
#include "canon/textures.hpp"
#include "gpusolver/cards.hpp"
#include "spot/spot_key_v2.hpp"

namespace gs::api {

namespace {

// Tie gs::api texture enums and flags strictly to gs::canon::textures so static_cast cannot drift.
static_assert(static_cast<uint8_t>(Suitedness::kRainbow) == static_cast<uint8_t>(canon::Suitedness::kRainbow));
static_assert(static_cast<uint8_t>(Suitedness::kTwoTone) == static_cast<uint8_t>(canon::Suitedness::kTwoTone));
static_assert(static_cast<uint8_t>(Suitedness::kDoubleSuited) ==
              static_cast<uint8_t>(canon::Suitedness::kDoubleSuited));
static_assert(static_cast<uint8_t>(Suitedness::kThreeFlush) ==
              static_cast<uint8_t>(canon::Suitedness::kThreeFlush));
static_assert(static_cast<uint8_t>(Suitedness::kFourFlush) == static_cast<uint8_t>(canon::Suitedness::kFourFlush));
static_assert(static_cast<uint8_t>(Suitedness::kMonotone) == static_cast<uint8_t>(canon::Suitedness::kMonotone));

static_assert(static_cast<uint8_t>(Pairedness::kUnpaired) == static_cast<uint8_t>(canon::Pairedness::kUnpaired));
static_assert(static_cast<uint8_t>(Pairedness::kPaired) == static_cast<uint8_t>(canon::Pairedness::kPaired));
static_assert(static_cast<uint8_t>(Pairedness::kTwoPair) == static_cast<uint8_t>(canon::Pairedness::kTwoPair));
static_assert(static_cast<uint8_t>(Pairedness::kTrips) == static_cast<uint8_t>(canon::Pairedness::kTrips));
static_assert(static_cast<uint8_t>(Pairedness::kFullHouse) == static_cast<uint8_t>(canon::Pairedness::kFullHouse));
static_assert(static_cast<uint8_t>(Pairedness::kQuads) == static_cast<uint8_t>(canon::Pairedness::kQuads));

static_assert(static_cast<uint8_t>(Connectedness::kDisconnected) ==
              static_cast<uint8_t>(canon::Connectedness::kDisconnected));
static_assert(static_cast<uint8_t>(Connectedness::kSemiConnected) ==
              static_cast<uint8_t>(canon::Connectedness::kSemiConnected));
static_assert(static_cast<uint8_t>(Connectedness::kConnected) ==
              static_cast<uint8_t>(canon::Connectedness::kConnected));
static_assert(static_cast<uint8_t>(Connectedness::kHighlyConnected) ==
              static_cast<uint8_t>(canon::Connectedness::kHighlyConnected));

static_assert(static_cast<uint8_t>(HighCardClass::kAceHigh) ==
              static_cast<uint8_t>(canon::HighCardClass::kAceHigh));
static_assert(static_cast<uint8_t>(HighCardClass::kKingHigh) ==
              static_cast<uint8_t>(canon::HighCardClass::kKingHigh));
static_assert(static_cast<uint8_t>(HighCardClass::kQueenHigh) ==
              static_cast<uint8_t>(canon::HighCardClass::kQueenHigh));
static_assert(static_cast<uint8_t>(HighCardClass::kJackHigh) ==
              static_cast<uint8_t>(canon::HighCardClass::kJackHigh));
static_assert(static_cast<uint8_t>(HighCardClass::kTenHigh) ==
              static_cast<uint8_t>(canon::HighCardClass::kTenHigh));
static_assert(static_cast<uint8_t>(HighCardClass::kLow) == static_cast<uint8_t>(canon::HighCardClass::kLow));

static_assert(static_cast<uint8_t>(Wetness::kDry) == static_cast<uint8_t>(canon::Wetness::kDry));
static_assert(static_cast<uint8_t>(Wetness::kMedium) == static_cast<uint8_t>(canon::Wetness::kMedium));
static_assert(static_cast<uint8_t>(Wetness::kWet) == static_cast<uint8_t>(canon::Wetness::kWet));

static_assert(static_cast<uint32_t>(kTexFlushPossible) == static_cast<uint32_t>(canon::kTexFlushPossible));
static_assert(static_cast<uint32_t>(kTexFourToFlush) == static_cast<uint32_t>(canon::kTexFourToFlush));
static_assert(static_cast<uint32_t>(kTexFlushDrawPossible) == static_cast<uint32_t>(canon::kTexFlushDrawPossible));
static_assert(static_cast<uint32_t>(kTexStraightPossible) == static_cast<uint32_t>(canon::kTexStraightPossible));
static_assert(static_cast<uint32_t>(kTexFourToStraight) == static_cast<uint32_t>(canon::kTexFourToStraight));
static_assert(static_cast<uint32_t>(kTexStraightOnBoard) == static_cast<uint32_t>(canon::kTexStraightOnBoard));

static_assert(static_cast<uint32_t>(kTransTurnCompletesFlush) ==
              static_cast<uint32_t>(canon::kTransTurnCompletesFlush));
static_assert(static_cast<uint32_t>(kTransTurnAddsFlushDraw) ==
              static_cast<uint32_t>(canon::kTransTurnAddsFlushDraw));
static_assert(static_cast<uint32_t>(kTransTurnPairsBoard) == static_cast<uint32_t>(canon::kTransTurnPairsBoard));
static_assert(static_cast<uint32_t>(kTransRiverCompletesFlush) ==
              static_cast<uint32_t>(canon::kTransRiverCompletesFlush));
static_assert(static_cast<uint32_t>(kTransRiverPairsBoard) == static_cast<uint32_t>(canon::kTransRiverPairsBoard));

void set_status_noexcept(Status& st, Code code, const char* msg) noexcept {
  st.code = code;
  st.location.clear();
  try {
    st.message.assign(msg ? msg : "");
  } catch (...) {
    st.message.clear();
  }
}

bool to_cards(const I32Vec& in, std::vector<Card>& out, Status& st) {
  out.clear();
  out.reserve(in.size());
  for (int32_t v : in) {
    if (v < 0 || v >= kNumCards) {
      set_status_noexcept(st, Code::kInvalidArgument, "card index out of range [0, 52)");
      return false;
    }
    out.push_back(Card(v));
  }
  return true;
}

CanonicalBoard wrap_canonical(const canon::CanonicalResult& cr) {
  CanonicalBoard out;
  out.canonical.reserve(cr.canonical.size());
  for (Card c : cr.canonical) out.canonical.push_back(int32_t(c));
  out.suit_perm = cr.suit_perm;
  out.index = cr.index;
  out.multiplicity = cr.multiplicity;
  return out;
}

}  // namespace

CanonicalBoard canonicalize_board(const I32Vec& board, BoardOrder order) noexcept {
  CanonicalBoard out;
  try {
    std::vector<Card> cards;
    if (!to_cards(board, cards, out.status)) return out;
    const bool ordered = order == BoardOrder::kOrderedStreets;
    return wrap_canonical(canon::canonicalize_board(cards, ordered));
  } catch (const std::invalid_argument& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::overflow_error&) {
    set_status_noexcept(out.status, Code::kInvalidArgument, "canonicalizer count overflow");
  } catch (const std::bad_alloc&) {
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    set_status_noexcept(out.status, Code::kInternal, "canonicalize_board failed");
  } catch (...) {
    set_status_noexcept(out.status, Code::kInternal, "canonicalize_board failed");
  }
  return out;
}

std::optional<uint64_t> board_index(const I32Vec& board, BoardOrder order) noexcept {
  try {
    if (board.size() < 3 || board.size() > 5) return std::nullopt;
    std::array<Card, 5> buf{};
    for (size_t i = 0; i < board.size(); ++i) {
      if (board[i] < 0 || board[i] >= kNumCards) return std::nullopt;
      buf[i] = Card(board[i]);
    }
    const bool ordered = order == BoardOrder::kOrderedStreets;
    const auto& idx = canon::board_indexer(int(board.size()), ordered);
    return idx.index(std::span<const Card>(buf.data(), board.size()));
  } catch (...) {
    return std::nullopt;
  }
}

CanonicalBoard board_from_index(int32_t num_cards, uint64_t index, BoardOrder order) noexcept {
  CanonicalBoard out;
  try {
    const bool ordered = order == BoardOrder::kOrderedStreets;
    return wrap_canonical(canon::board_from_index(num_cards, index, ordered));
  } catch (const std::out_of_range& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::invalid_argument& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::overflow_error&) {
    set_status_noexcept(out.status, Code::kInvalidArgument, "canonicalizer count overflow");
  } catch (const std::bad_alloc&) {
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    set_status_noexcept(out.status, Code::kInternal, "board_from_index failed");
  } catch (...) {
    set_status_noexcept(out.status, Code::kInternal, "board_from_index failed");
  }
  return out;
}

uint64_t board_class_count(int32_t num_cards, BoardOrder order) noexcept {
  try {
    if (num_cards < 3 || num_cards > 5) return 0;
    return canon::board_indexer(num_cards, order == BoardOrder::kOrderedStreets).total_classes();
  } catch (...) {
    return 0;
  }
}

FlopWeights flop_weights() noexcept {
  FlopWeights out;
  try {
    const auto& w = canon::flop_weights();
    out.weights.reserve(w.size());
    for (uint8_t v : w) out.weights.push_back(int32_t(v));
    return out;
  } catch (const std::bad_alloc&) {
    out.weights.clear();
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    out.weights.clear();
    set_status_noexcept(out.status, Code::kInternal, "flop_weights failed");
  } catch (...) {
    out.weights.clear();
    set_status_noexcept(out.status, Code::kInternal, "flop_weights failed");
  }
  return out;
}

int32_t flop_weight(int32_t flop_index) noexcept {
  try {
    if (flop_index < 0 || flop_index >= kNumCanonicalFlops) return 0;
    return int32_t(canon::flop_weight(uint32_t(flop_index)));
  } catch (...) {
    return 0;
  }
}

BoardTexture board_texture(const I32Vec& board) noexcept {
  BoardTexture out;
  try {
    std::vector<Card> cards;
    if (!to_cards(board, cards, out.status)) return out;
    canon::TextureInfo t = canon::classify_texture(cards);
    out.suitedness = static_cast<Suitedness>(t.suitedness);
    out.pairedness = static_cast<Pairedness>(t.pairedness);
    out.connectedness = static_cast<Connectedness>(t.connectedness);
    out.high_card = static_cast<HighCardClass>(t.high_card);
    out.wetness = static_cast<Wetness>(t.wetness);
    out.high_rank = t.high_rank;
    out.broadway_count = t.broadway_count;
    out.min_gap = t.min_gap;
    out.total_gap = t.total_gap;
    out.straight_windows_3 = t.straight_windows_3;
    out.straight_windows_2 = t.straight_windows_2;
    out.flags = t.flags;
    out.wetness_score = t.wetness_score;
    out.tags = std::move(t.tags);
  } catch (const std::invalid_argument& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::bad_alloc&) {
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    set_status_noexcept(out.status, Code::kInternal, "board_texture failed");
  } catch (...) {
    set_status_noexcept(out.status, Code::kInternal, "board_texture failed");
  }
  return out;
}

BoardTransitions board_transitions(const I32Vec& ordered_board) noexcept {
  BoardTransitions out;
  try {
    std::vector<Card> cards;
    if (!to_cards(ordered_board, cards, out.status)) return out;
    canon::TransitionInfo t = canon::classify_transitions(cards);
    out.flags = t.flags;
    out.tags = std::move(t.tags);
  } catch (const std::invalid_argument& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::bad_alloc&) {
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    set_status_noexcept(out.status, Code::kInternal, "board_transitions failed");
  } catch (...) {
    set_status_noexcept(out.status, Code::kInternal, "board_transitions failed");
  }
  return out;
}

SpotKeyV2 spot_key_v2(const std::string& spot_json) noexcept {
  SpotKeyV2 out;
  try {
    spot::SpotKeyV2Result r = spot::spot_key_v2(spot_json);
    out.status = std::move(r.status);
    out.spot_key = std::move(r.spot_key);
    out.canonical_json = std::move(r.canonical_json);
    out.canonical_board.reserve(r.canonical_board.size());
    for (Card c : r.canonical_board) out.canonical_board.push_back(int32_t(c));
    out.suit_perm = r.suit_perm;
    out.board_index = r.board_index;
  } catch (const std::invalid_argument& e) {
    set_status_noexcept(out.status, Code::kInvalidArgument, e.what());
  } catch (const std::overflow_error&) {
    set_status_noexcept(out.status, Code::kInvalidArgument, "canonicalizer count overflow");
  } catch (const std::bad_alloc&) {
    set_status_noexcept(out.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception&) {
    set_status_noexcept(out.status, Code::kInternal, "spot_key_v2 failed");
  } catch (...) {
    set_status_noexcept(out.status, Code::kInternal, "spot_key_v2 failed");
  }
  return out;
}

}  // namespace gs::api
