// gs::api poker services (poker.hpp). Ranges and class tables are real (range.hpp, combos.hpp); Pio size
// syntax is a minimal mapping (bare numbers = % pot) until E4 implements the full grammar; check_spot is a
// stub that only validates the JSON envelope (E4); classify_board is v0.2 (E6).
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <stdexcept>

#include "api/internal.hpp"
#include "api/stub/stub_backend.hpp"
#include "api/stub/stub_game.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_config.hpp"
#include "gsol/hu_spot.hpp"
#include "nav/navigator.hpp"

namespace gs::api {

namespace {

int class_index(int combo) { return hand_class_of_combo(combo); }  // public helpers: hand_classes.hpp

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
      out = {Code::kParseError, from_fmt == kPathPio ? "expected a Pio node id (r:0...)" : "expected a canonical path",
             path};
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
