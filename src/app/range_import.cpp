#include "app/range_import.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/cards.hpp"
#include "app/pk_range.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

std::string_view trim_sv(std::string_view s) {
  auto sp = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  while (!s.empty() && sp(s.front())) s.remove_prefix(1);
  while (!s.empty() && sp(s.back())) s.remove_suffix(1);
  return s;
}

float round4(float w) { return clamp_weight(std::round(w * 10000.0f) / 10000.0f); }

bool parse_number_sv(std::string_view s, double& out, bool& has_percent) {
  s = trim_sv(s);
  has_percent = false;
  if (!s.empty() && s.back() == '%') {
    has_percent = true;
    s.remove_suffix(1);
    s = trim_sv(s);
  }
  if (s.empty()) return false;
  std::string tmp(s);
  char* end = nullptr;
  const double v = std::strtod(tmp.c_str(), &end);
  if (end == tmp.c_str() || !end || *end != '\0' || !std::isfinite(v)) return false;
  out = v;
  return true;
}

// Splits `body` on commas, semicolons, and whitespace into non-empty tokens.
std::vector<std::string_view> split_tokens(std::string_view body) {
  std::vector<std::string_view> out;
  size_t i = 0;
  const size_t n = body.size();
  auto sep = [](char c) {
    return c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c)) != 0;
  };
  while (i < n) {
    while (i < n && sep(body[i])) ++i;
    if (i >= n) break;
    const size_t start = i;
    while (i < n && !sep(body[i])) ++i;
    // Allow spaces around ':' inside a token like "AKs : 0.5" only if standard syntax doesn't split;
    // keep simple whitespace/comma/semicolon separation.
    out.push_back(body.substr(start, i - start));
  }
  return out;
}

struct Segment {
  bool bracketed = false;
  double raw_weight = 1.0;
  bool has_percent = false;
  bool has_decimal = false;
  std::string_view body;
};

bool apply_token_list(std::vector<float>& weights, std::string_view body, bool has_block_weight, float block_weight,
                      std::string& error) {
  const auto tokens = split_tokens(body);
  for (const std::string_view tok : tokens) {
    std::string_view hand_part = tok;
    float w = has_block_weight ? block_weight : 1.0f;
    bool explicit_weight = false;

    const size_t colon = tok.find(':');
    if (colon != std::string_view::npos) {
      hand_part = trim_sv(tok.substr(0, colon));
      const std::string_view w_sv = trim_sv(tok.substr(colon + 1));
      double parsed = 0.0;
      bool pct = false;
      if (!parse_number_sv(w_sv, parsed, pct)) {
        error = "invalid range token '" + std::string(tok) + "': weight is not a number";
        return false;
      }
      if (pct) {
        if (parsed < 0.0 || parsed > 100.0) {
          error = "invalid range token '" + std::string(tok) + "': percentage weight must be in [0, 100]";
          return false;
        }
        parsed /= 100.0;
      } else if (parsed < 0.0 || parsed > 1.0) {
        error = "invalid range token '" + std::string(tok) + "': weight must be in [0, 1]";
        return false;
      }
      w = has_block_weight ? round4(block_weight * float(parsed)) : round4(float(parsed));
      explicit_weight = true;
    }

    if (hand_part.empty()) {
      error = "invalid range token '" + std::string(tok) + "': missing hand";
      return false;
    }

    // Parse the hand selector alone (at weight 1) via the engine's canonical parser so all hand syntax
    // (AA, AKs, AKo, QQ+, TT-77, 87s-54s, AhKh) is validated identically to gs::api::parse_range.
    const gs::api::RangeParse r = gs::api::parse_range(std::string(hand_part));
    if (!r.status.ok() || r.weights.size() != size_t(kNumCombos)) {
      error = r.status.ok() ? "invalid range token '" + std::string(tok) + "'" : r.status.message;
      return false;
    }

    const float final_w = (has_block_weight || explicit_weight) ? round4(w) : 1.0f;
    for (size_t c = 0; c < size_t(kNumCombos); ++c) {
      if (r.weights[c] > 0.0f) weights[c] = final_w;
    }
  }
  return true;
}

}  // namespace

RangeImportResult import_range_text(std::string_view text) {
  RangeImportResult res;
  res.weights.assign(size_t(kNumCombos), 0.0f);

  const std::string_view trimmed = trim_sv(text);
  if (trimmed.empty()) {
    res.ok = true;
    return res;
  }

  // Fast path: if there are no brackets, no '%', no newlines/semicolons, and no consecutive commas,
  // try gs::api::parse_range directly first so exact engine behavior and error spans are preserved.
  const bool has_bracket = trimmed.find('[') != std::string_view::npos || trimmed.find(']') != std::string_view::npos;
  const bool has_special = has_bracket || trimmed.find('%') != std::string_view::npos ||
                           trimmed.find(';') != std::string_view::npos ||
                           trimmed.find('\n') != std::string_view::npos ||
                           trimmed.find('\r') != std::string_view::npos;

  if (!has_special) {
    const gs::api::RangeParse direct = gs::api::parse_range(std::string(trimmed));
    if (direct.status.ok() && direct.weights.size() == size_t(kNumCombos)) {
      res.ok = true;
      res.weights = direct.weights;
      return res;
    }
    // Fall through only if whitespace-separated tokens (e.g. "AA KK QQ") might succeed.
    bool has_ws_between = false;
    for (char c : trimmed) {
      if (std::isspace(static_cast<unsigned char>(c))) {
        has_ws_between = true;
        break;
      }
    }
    if (!has_ws_between && trimmed.find(",,") == std::string_view::npos && trimmed.back() != ',' &&
        trimmed.front() != ',') {
      res.error = direct.status.message;
      return res;
    }
  }

  // Segment the input into plain segments and [w]...[/w] bracket segments.
  std::vector<Segment> segments;
  size_t pos = 0;
  const size_t n = trimmed.size();
  while (pos < n) {
    const size_t lb = trimmed.find('[', pos);
    const size_t rb_stray = trimmed.find(']', pos);
    if (rb_stray != std::string_view::npos && (lb == std::string_view::npos || rb_stray < lb)) {
      res.error = "unexpected ']' in range text";
      return res;
    }
    if (lb == std::string_view::npos) {
      segments.push_back(Segment{false, 1.0, false, false, trimmed.substr(pos)});
      break;
    }
    if (lb > pos) {
      segments.push_back(Segment{false, 1.0, false, false, trimmed.substr(pos, lb - pos)});
    }
    const size_t rb = trimmed.find(']', lb + 1);
    if (rb == std::string_view::npos) {
      res.error = "unclosed '[' weight tag in range text";
      return res;
    }
    const std::string_view tag = trim_sv(trimmed.substr(lb + 1, rb - lb - 1));
    if (tag.empty()) {
      res.error = "empty bracket weight tag '[]'";
      return res;
    }
    if (tag.front() == '/') {
      res.error = "unexpected closing tag '[" + std::string(tag) + "]' without matching opening tag";
      return res;
    }
    double w_val = 0.0;
    bool pct = false;
    if (!parse_number_sv(tag, w_val, pct)) {
      res.error = "invalid bracket weight '[" + std::string(tag) + "]': expected a number";
      return res;
    }
    if (w_val < 0.0 || w_val > 100.0) {
      res.error = "bracket weight '[" + std::string(tag) + "]' out of range (expected 0 to 100)";
      return res;
    }
    // Find the matching closing tag [/tag]. Reject nested '[' inside the block.
    const size_t next_lb = trimmed.find('[', rb + 1);
    if (next_lb == std::string_view::npos) {
      res.error = "unclosed bracket weight '[" + std::string(tag) + "]': expected '[/" + std::string(tag) + "]'";
      return res;
    }
    const size_t close_rb = trimmed.find(']', next_lb + 1);
    if (close_rb == std::string_view::npos) {
      res.error = "unclosed closing tag for '[" + std::string(tag) + "]'";
      return res;
    }
    const std::string_view close_tag = trim_sv(trimmed.substr(next_lb + 1, close_rb - next_lb - 1));
    if (close_tag.empty() || close_tag.front() != '/') {
      res.error = "nested or unclosed bracket tag before '[" + std::string(close_tag) + "]'";
      return res;
    }
    const std::string_view close_inner = trim_sv(close_tag.substr(1));
    double close_val = 0.0;
    bool close_pct = false;
    if (!parse_number_sv(close_inner, close_val, close_pct) || std::fabs(close_val - w_val) > 1e-6 ||
        close_pct != pct) {
      res.error = "mismatched closing tag '[" + std::string(close_tag) + "]' for '[" + std::string(tag) + "]'";
      return res;
    }
    res.used_brackets = true;
    const bool has_decimal = tag.find('.') != std::string_view::npos;
    segments.push_back(Segment{true, w_val, pct, has_decimal, trimmed.substr(rb + 1, next_lb - rb - 1)});
    pos = close_rb + 1;
  }

  // Decide bracket scale: percentage (0..100) if any bracket tag has '%' or value > 1.0, or if an integer
  // '[1]' tag (no '.') appears without any fractional decimal tag in (0, 1); otherwise fraction (0..1).
  bool bracket_is_percent = false;
  bool has_int_one = false;
  bool has_decimal_fraction = false;
  for (const auto& seg : segments) {
    if (!seg.bracketed) continue;
    if (seg.has_percent || seg.raw_weight > 1.0) {
      bracket_is_percent = true;
      break;
    }
    if (seg.has_decimal && seg.raw_weight > 0.0 && seg.raw_weight < 1.0) has_decimal_fraction = true;
    if (!seg.has_decimal && std::fabs(seg.raw_weight - 1.0) < 1e-9) has_int_one = true;
  }
  if (!bracket_is_percent && has_int_one && !has_decimal_fraction) bracket_is_percent = true;

  for (const auto& seg : segments) {
    float bw = 1.0f;
    if (seg.bracketed) {
      bw = bracket_is_percent ? round4(float(seg.raw_weight / 100.0)) : round4(float(seg.raw_weight));
    }
    if (!apply_token_list(res.weights, seg.body, seg.bracketed, bw, res.error)) {
      res.weights.clear();
      return res;
    }
  }

  res.ok = true;
  return res;
}

std::vector<float> combine_ranges(std::span<const float> a, std::span<const float> b, RangeArithOp op,
                                  const std::vector<uint8_t>* locked) {
  std::vector<float> out(size_t(kNumCombos), 0.0f);
  for (size_t c = 0; c < size_t(kNumCombos); ++c) {
    const float wa = c < a.size() ? clamp_weight(a[c]) : 0.0f;
    if (locked && c < locked->size() && (*locked)[c] != 0) {
      out[c] = wa;
      continue;
    }
    const float wb = c < b.size() ? clamp_weight(b[c]) : 0.0f;
    float v = wa;
    switch (op) {
      case RangeArithOp::kAdd: v = wa + wb; break;
      case RangeArithOp::kSub: v = wa - wb; break;
      case RangeArithOp::kMax: v = std::max(wa, wb); break;
      case RangeArithOp::kMin: v = std::min(wa, wb); break;
    }
    out[c] = round4(v);
  }
  return out;
}

std::string arith_label(RangeArithOp op) {
  switch (op) {
    case RangeArithOp::kAdd: return "Add Range";
    case RangeArithOp::kSub: return "Subtract Range";
    case RangeArithOp::kMax: return "Max Range";
    case RangeArithOp::kMin: return "Min Range";
  }
  return "Range Arithmetic";
}

}  // namespace gs::app
