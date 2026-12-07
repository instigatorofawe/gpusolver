// gs::api poker services (poker.hpp). Ranges and class tables are real (range.hpp, combos.hpp); sizes,
// check_spot and Pio configuration text live in spot_api.cpp (E4); classify_board is the E6 classifier
// (src/core/hand_categories.cpp) with the W1 table (categories.cpp).
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <new>
#include <stdexcept>
#include <string>

#include "api/internal.hpp"
#include "api/stub/stub_backend.hpp"
#include "api/stub/stub_game.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_config.hpp"
#include "gsol/hu_spot.hpp"
#include "nav/navigator.hpp"

namespace gs::api {

namespace {

int class_index(int combo) { return hand_class_of_combo(combo); }  // public helpers: hand_classes.hpp

}  // namespace

RangeParse parse_range(const std::string& text) noexcept {
  RangeParse r;
  try {
    const Range rg = Range::parse(text);
    r.weights.assign(rg.weights().begin(), rg.weights().end());
    for (float w : r.weights) r.combos += w;
    r.normalized = rg.to_string();
  } catch (const RangeParseError& e) {
    r.status = {Code::kParseError, e.what(), ""};
    r.weights.clear();
  } catch (const std::bad_alloc&) {
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    r.status = {Code::kInternal, "parse_range failed", ""};
  }
  return r;
}

std::string format_range(const FloatVec& weights) noexcept {
  try {
    if (weights.size() != size_t(kNumCombos)) return {};
    Range rg;
    for (int c = 0; c < kNumCombos; ++c) rg.set_weight(c, std::clamp(weights[size_t(c)], 0.f, 1.f));
    return rg.to_string();
  } catch (...) {
    return {};
  }
}

// parse_sizes, check_spot and the Pio configuration text: src/api/spot_api.cpp (E4).

I32Vec class_of_combo() noexcept {
  try {
    I32Vec v(kNumCombos);
    for (int c = 0; c < kNumCombos; ++c) v[size_t(c)] = class_index(c);
    return v;
  } catch (...) {
    return {};
  }
}

StringVec class_names() noexcept {
  try {
    StringVec v(kNumClasses);
    for (int c = 0; c < kNumClasses; ++c) v[size_t(c)] = hand_class_name(c);
    return v;
  } catch (...) {
    return {};
  }
}

std::string convert_path(const std::string& spot_json, const std::string& path, int32_t from_fmt, int32_t to_fmt,
                         Status& out) noexcept {
  try {
    out = {};
    if ((from_fmt != kPathCanonical && from_fmt != kPathPio) || (to_fmt != kPathCanonical && to_fmt != kPathPio)) {
      out = {Code::kInvalidArgument, "unknown path format", ""};
      return {};
    }
    const bool is_pio = path.rfind("r:0", 0) == 0;
    if ((from_fmt == kPathPio) != is_pio) {
      out = {Code::kParseError,
             from_fmt == kPathPio ? "expected a node id in the r:0 form (r:0...)" : "expected a canonical path", path};
      return {};
    }
    // E3: the engine's own tree (paths do not depend on isomorphism, so the tree-only navigator runs without it).
    const solfile::HuSpot sp = solfile::hu_spot_compiler()(spot_json.empty() ? stub::default_stub_spot_json() : spot_json);
    const ActionTree tree(sp.config);
    const CardMask bm = mask_of(sp.board);
    const PrivateHands h0 = private_hands(sp.ranges[0], bm), h1 = private_hands(sp.ranges[1], bm);
    const nav::Navigator nav(tree, sp.board, {h0.hands, h1.hands}, {h0.weights, h1.weights}, false, sp.meta);
    return to_fmt == kPathPio ? nav.to_pio(path, out) : nav.canonical_path(path, out);
  } catch (const std::invalid_argument& e) {
    out = {Code::kInvalidArgument, e.what(), ""};
  } catch (const solfile::json::ParseError& e) {
    out = {Code::kParseError, e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "convert_path failed", ""};
  }
  return {};
}

Categories classify_board(const I32Vec& board) noexcept {
  Categories c;
  try {
    if (board.size() < 3 || board.size() > 5) {
      c.status = {Code::kInvalidArgument, "a board has 3 to 5 cards", ""};
      return c;
    }
    CardMask seen = 0;
    for (int32_t card : board) {
      if (card < 0 || card >= kNumCards) {
        c.status = {Code::kInvalidArgument, "board card outside 0-51", std::to_string(card)};
        return c;
      }
      if (seen & card_bit(Card(card))) {
        c.status = {Code::kInvalidArgument, "repeated board card", card_string(Card(card))};
        return c;
      }
      seen |= card_bit(Card(card));
    }
    classify_into(board, c.made, c.draws);
    c.draw_class.resize(c.made.size());
    for (size_t i = 0; i < c.made.size(); ++i)
      c.draw_class[i] = c.made[i] == kNoCategory ? kNoCategory : uint8_t(draw_class_of(c.draws[i]));
    const CategoryDefs defs = category_defs();
    for (const CategoryDef& d : defs.made) c.made_names.push_back(d.key);
    for (const CategoryDef& d : defs.draw_flags) c.draw_names.push_back(d.key);
  } catch (const std::bad_alloc&) {
    c = Categories{};
    c.status.code = Code::kOutOfMemory;
  } catch (...) {
    c = Categories{};
    c.status.code = Code::kInternal;
  }
  return c;
}

}  // namespace gs::api
