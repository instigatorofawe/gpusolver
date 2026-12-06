// gs::api poker services (poker.hpp). Ranges and class tables are real (range.hpp, combos.hpp); sizes,
// check_spot and Pio configuration text live in spot_api.cpp (E4); classify_board is v0.2 (E6).
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <stdexcept>

#include "api/internal.hpp"
#include "api/stub/stub_game.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_config.hpp"

namespace gs::api {

namespace {
constexpr char kRanks[] = "AKQJT98765432";  // grid order: row / column 0 = ace

int class_index(int combo) {
  const Hole h = combo_hole(combo);
  const int r1 = rank_of(h.c1), r2 = rank_of(h.c2);
  const int hi = std::max(r1, r2), lo = std::min(r1, r2);
  const int row = 12 - hi, col = 12 - lo;  // ace = 0
  if (hi == lo) return row * 13 + row;
  return suit_of(h.c1) == suit_of(h.c2) ? row * 13 + col : col * 13 + row;  // suited above the diagonal
}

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
    for (int row = 0; row < 13; ++row)
      for (int col = 0; col < 13; ++col) {
        std::string n;
        if (row == col) n = {kRanks[row], kRanks[row]};
        else if (row < col) n = {kRanks[row], kRanks[col], 's'};
        else n = {kRanks[col], kRanks[row], 'o'};
        v[size_t(row * 13 + col)] = n;
      }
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
      out = {Code::kParseError, from_fmt == kPathPio ? "expected a Pio node id (r:0...)" : "expected a canonical path",
             path};
      return {};
    }
    stub::StubGame g(stub::parse_stub_spot(spot_json));
    auto w = g.walk(path, out);
    if (!w) return {};
    return to_fmt == kPathPio ? g.pio_id(*w) : g.canonical(*w);
  } catch (const std::invalid_argument& e) {
    out = {Code::kInvalidArgument, e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "convert_path failed", ""};
  }
  return {};
}

Categories classify_board(const I32Vec&) noexcept {
  Categories c;
  c.status.code = Code::kUnsupported;
  try {
    c.status.message = "hand categories are v0.2 (E6)";
  } catch (...) {
  }
  return c;
}

}  // namespace gs::api
