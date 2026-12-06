// gs::api poker services (poker.hpp). Ranges and class tables are real (range.hpp, combos.hpp); Pio size
// syntax is a minimal mapping (bare numbers = % pot) until E4 implements the full grammar; check_spot is a
// stub that only validates the JSON envelope (E4); classify_board is v0.2 (E6).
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

uint64_t fnv1a(const std::string& s) {
  uint64_t h = 1469598103934665603ull;
  for (char c : s) h = (h ^ uint8_t(c)) * 1099511628211ull;
  return h;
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

SizeParse parse_sizes(const std::string& text, bool for_raise, bool pio_syntax) noexcept {
  SizeParse r;
  try {
    std::string engine;
    // Element offsets in `text`, to report error_pos.
    std::vector<size_t> starts;
    size_t p = 0;
    while (p <= text.size()) {
      size_t q = text.find(',', p);
      if (q == std::string::npos) q = text.size();
      std::string el = text.substr(p, q - p);
      size_t a = 0;
      while (a < el.size() && std::isspace(static_cast<unsigned char>(el[a]))) ++a;
      size_t b = el.size();
      while (b > a && std::isspace(static_cast<unsigned char>(el[b - 1]))) --b;
      el = el.substr(a, b - a);
      if (!el.empty()) {
        // Pio: a bare number is % of the pot (gui.md §2.3); W0 maps only that case, E4 the full grammar.
        if (pio_syntax && std::all_of(el.begin(), el.end(), [](char c) { return std::isdigit(c) || c == '.'; }))
          el += "%";
        starts.push_back(p + a);
        try {
          parse_bet_sizes(el, for_raise);
        } catch (const std::invalid_argument& e) {
          r.status = {Code::kParseError, e.what(), ""};
          r.error_pos = int32_t(p + a);
          return r;
        }
        engine += (engine.empty() ? "" : ", ") + el;
      }
      p = q + 1;
    }
    const auto sizes = parse_bet_sizes(engine, for_raise);
    for (size_t i = 0; i < sizes.size(); ++i) r.normalized += (i ? ", " : "") + to_string(sizes[i]);
  } catch (const std::invalid_argument& e) {
    r.status = {Code::kParseError, e.what(), ""};
    r.error_pos = 0;
  } catch (...) {
    r.status = {Code::kInternal, "parse_sizes failed", ""};
  }
  return r;
}

SpotCheck check_spot(const std::string& spot_json) noexcept {
  SpotCheck c;
  try {
    if (detail::json_raw_value(spot_json, "schema") != "\"gs.spot/1\"") {
      c.status = {Code::kInvalidArgument, "not a gs.spot/1 document", "/schema"};
      c.diagnostics.push_back({2, "/schema", "expected \"gs.spot/1\""});
      return c;
    }
    stub::parse_stub_spot(spot_json);  // board, pot, stacks, ranges
    c.diagnostics.push_back({0, "", "stub check: only board, pot, stacks and ranges were checked (E4)"});
    c.normalized_json = spot_json;
    char key[32];
    std::snprintf(key, sizeof key, "1:%016llx", (unsigned long long)fnv1a(spot_json));
    c.spot_key = key;
  } catch (const RangeParseError& e) {
    c.status = {Code::kParseError, e.what(), "/ranges"};
    c.diagnostics.push_back({2, "/ranges", e.what()});
  } catch (const std::invalid_argument& e) {
    c.status = {Code::kInvalidArgument, e.what(), "/start"};
    c.diagnostics.push_back({2, "/start", e.what()});
  } catch (...) {
    c.status = {Code::kInternal, "check_spot failed", ""};
  }
  return c;
}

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
