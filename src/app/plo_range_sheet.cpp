#include "app/plo_range_sheet.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <nlohmann/json.hpp>
#include <unordered_map>

#include "app/format.hpp"
#include "app/plo_browser.hpp"

namespace gs::app {

namespace {

using Json = nlohmann::json;

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

std::string pct_plain(double pct) {
  const double v = std::round(pct * 100.0) / 100.0;
  if (std::abs(v - std::round(v)) < 1e-6) return std::to_string(int64_t(std::llround(v)));
  if (std::abs(v * 10.0 - std::round(v * 10.0)) < 1e-6) return NumberFormat::fixed(v, 1);
  return NumberFormat::fixed(v, 2);
}

std::string rank_range_token(int r_hi, int r_lo) {
  if (r_hi == r_lo) return std::string(1, rank_char(r_hi));
  return std::string("[") + rank_char(r_hi) + "-" + rank_char(r_lo) + "]";
}

uint64_t binom52_u64(int k) {
  if (k < 0 || k > 52) return 0;
  uint64_t r = 1;
  for (int i = 1; i <= k; ++i) r = r * uint64_t(52 - k + i) / uint64_t(i);
  return r;
}

// ---- Lazily-built PLO4 colex lookup table (270,725 hands, ~3.5 MB, built once in ~2 ms) --------------------

struct Plo4Table {
  static constexpr uint32_t kCount = 270725;

  std::vector<uint64_t> mask;
  std::vector<uint8_t> top2s;
  std::vector<uint8_t> pair;   // 0=no_pair, 1=one_pair, 2=two_pair, 3=trips, 4=quads
  std::vector<uint8_t> suits;  // 0=rainbow, 1=single_suited, 2=double_suited, 3=three_suited, 4=monotone
  std::vector<uint16_t> iso;   // 0..16431 canonical preflop suit-isomorphism class

  Plo4Table() {
    mask.resize(kCount);
    top2s.resize(kCount);
    pair.resize(kCount);
    suits.resize(kCount);
    // Exact Waugh RoundIndexer({4}) preflop class indices (plo.md §3.6-§3.7), fetched through gs::api.
    iso = gs::api::preflop_class_of_hand("plo4");
    if (iso.size() != kCount) iso.assign(kCount, 0);

    uint32_t idx = 0;
    for (int c3 = 3; c3 < 52; ++c3) {
      const int r3 = c3 >> 2;
      const int s3 = c3 & 3;
      for (int c2 = 2; c2 < c3; ++c2) {
        const int r2 = c2 >> 2;
        const int s2 = c2 & 3;
        for (int c1 = 1; c1 < c2; ++c1) {
          const int r1 = c1 >> 2;
          const int s1 = c1 & 3;
          for (int c0 = 0; c0 < c1; ++c0) {
            const int r0 = c0 >> 2;
            const int s0 = c0 & 3;

            mask[idx] = (uint64_t{1} << c0) | (uint64_t{1} << c1) | (uint64_t{1} << c2) | (uint64_t{1} << c3);

            const int row = 12 - r3;
            const int col = 12 - r2;
            if (r3 == r2) {
              top2s[idx] = uint8_t(row * 13 + row);
            } else {
              const bool suited = (s0 == s3 || s1 == s3 || s2 == s3);
              top2s[idx] = uint8_t(suited ? row * 13 + col : col * 13 + row);
            }

            uint8_t pc = 0;
            if (r0 == r3)
              pc = 4;
            else if (r0 == r2 || r1 == r3)
              pc = 3;
            else if (r0 == r1 && r2 == r3)
              pc = 2;
            else if (r0 == r1 || r1 == r2 || r2 == r3)
              pc = 1;
            else
              pc = 0;
            pair[idx] = pc;

            int sc[4] = {0, 0, 0, 0};
            ++sc[s0];
            ++sc[s1];
            ++sc[s2];
            ++sc[s3];
            int cmax = 0, pairs_of_suits = 0;
            for (int k = 0; k < 4; ++k) {
              if (sc[k] > cmax) cmax = sc[k];
              if (sc[k] == 2) ++pairs_of_suits;
            }
            uint8_t su = 0;
            if (cmax == 4)
              su = 4;
            else if (cmax == 3)
              su = 3;
            else if (pairs_of_suits == 2)
              su = 2;
            else if (cmax == 2)
              su = 1;
            else
              su = 0;
            suits[idx] = su;
            ++idx;
          }
        }
      }
    }
  }
};

const Plo4Table& plo4_table() {
  static const Plo4Table t;
  return t;
}

struct PairMeta {
  const char* key;
  const char* label;
  const char* pattern;
};
constexpr std::array<PairMeta, 5> kPairMeta = {{
    {"no_pair", "No pair", "$np"},
    {"one_pair", "One pair", "$1p"},
    {"two_pair", "Two pair", "$2p"},
    {"trips", "Trips", "RRR*!RRRR"},
    {"quads", "Quads", "RRRR"},
}};

// Order displayed in Class tree (plo_ui.md §4.3): pairs quads -> no pair.
constexpr std::array<int, 5> kPairDisplayOrder = {4, 3, 2, 1, 0};

std::string variant_pair_pattern(int pi, std::string_view variant) {
  const int k = hand_cards_for_variant(variant);
  switch (pi) {
    case 0: return "$np";
    case 1: return "$1p";
    case 2: return "$2p";
    case 3: return "RRR" + std::string(size_t(std::max(0, k - 3)), '*') + "!RRRR" +
                   std::string(size_t(std::max(0, k - 4)), '*');
    case 4: return "RRRR" + std::string(size_t(std::max(0, k - 4)), '*');
    default: return "";
  }
}

struct VariantSuitRow {
  int suit_idx;  // 0=rainbow, 1=ss, 2=ds, 3=3s, 4=monotone, 5=triple_suited
  std::string key;
  std::string label;
  std::string pattern;
};

std::vector<VariantSuitRow> variant_suit_rows(std::string_view variant) {
  std::vector<VariantSuitRow> out;
  for (const auto& c : plo_suit_chips(variant)) {
    switch (c.chip) {
      case PloSuitChip::kDs: out.push_back({2, "double_suited", "Double-suited", c.pl2}); break;
      case PloSuitChip::kTripleSuited: out.push_back({5, "triple_suited", "Triple-suited", c.pl2}); break;
      case PloSuitChip::kSs: out.push_back({1, "single_suited", "Single-suited", c.pl2}); break;
      case PloSuitChip::kRainbow: out.push_back({0, "rainbow", "Rainbow", c.pl2}); break;
      case PloSuitChip::kThreeSuited: out.push_back({3, "three_suited", "Three-suited", c.pl2}); break;
      case PloSuitChip::kMonotone: out.push_back({4, "monotone", "Monotone", c.pl2}); break;
      default: break;
    }
  }
  return out;
}

// Rewrite top-level comma-separated `, X@0` terms into exclusions `!(X)` so `!(...)` re-includes erased cells.
std::string rewrite_zero_weights_to_exclusions(std::string_view expr) {
  std::vector<std::string> terms;
  int paren = 0, bracket = 0;
  size_t start = 0;
  for (size_t i = 0; i <= expr.size(); ++i) {
    if (i < expr.size()) {
      const char ch = expr[i];
      if (ch == '(') ++paren;
      else if (ch == ')' && paren > 0) --paren;
      else if (ch == '[') ++bracket;
      else if (ch == ']' && bracket > 0) --bracket;
    }
    if (i == expr.size() || (expr[i] == ',' && paren == 0 && bracket == 0)) {
      const std::string t = trim(expr.substr(start, i - start));
      if (!t.empty()) terms.push_back(t);
      start = i + 1;
    }
  }
  std::string acc;
  for (const std::string& t : terms) {
    // Check if `t` ends with `@0` (or `@0.0` / `@0%` etc. where weight == 0).
    bool is_zero = false;
    std::string base = t;
    if (const size_t at = t.rfind('@'); at != std::string::npos) {
      // Ensure `@` is outside parens/brackets.
      int p = 0, b = 0;
      for (size_t j = 0; j < at; ++j) {
        if (t[j] == '(') ++p;
        else if (t[j] == ')' && p > 0) --p;
        else if (t[j] == '[') ++b;
        else if (t[j] == ']' && b > 0) --b;
      }
      if (p == 0 && b == 0) {
        const std::string wtxt = trim(std::string_view(t).substr(at + 1));
        double wv = -1.0;
        const auto r = std::from_chars(wtxt.data(), wtxt.data() + wtxt.size(), wv);
        if (r.ec == std::errc() && r.ptr == wtxt.data() + wtxt.size() && wv == 0.0) {
          is_zero = true;
          base = trim(std::string_view(t).substr(0, at));
        }
      }
    }
    if (is_zero) {
      if (!acc.empty() && !base.empty()) acc = "(" + acc + ")!(" + base + ")";
    } else {
      acc = acc.empty() ? t : (acc + ", " + t);
    }
  }
  return acc;
}

}  // namespace

// ---- PL2 macro help & top2s cell patterns ------------------------------------------------------------------

const std::vector<PloMacroHelp>& plo_macro_help() {
  static const std::vector<PloMacroHelp> kHelp = {
      {"$ds", "xxyy", "Double-suited: exactly two suits with two cards each (PLO5: xxyyz; PLO6: xxyyzw)."},
      {"$ss", "xxyz", "Single-suited: exactly one suit with two cards (PLO5: xxyzw; not in PLO6)."},
      {"$r", "wxyz", "Rainbow: all four cards of different suits (PLO4 only)."},
      {"$np", "!RR", "No pair: all cards have distinct ranks."},
      {"$1p", "RR!RRR!RROO", "One pair: exactly one pair, no trips or second pair."},
      {"$2p", "RROO!RRR", "Two pair: two distinct pairs, no trips."},
      {"$0g", "rundown (0 gaps)", "K distinct consecutive ranks (ace high only; A532 is not a rundown)."},
      {"$1g", "rundown (1 gap)", "K distinct ranks spanning K + 1 ranks (one gap)."},
      {"$2g", "rundown (2 gaps)", "K distinct ranks spanning K + 2 ranks (two gaps)."},
      {"xxxy", "three-suited", "Three cards of one suit and one of another (PLO4)."},
      {"xxxx", "monotone", "All four cards of the same suit (PLO4)."},
  };
  return kHelp;
}

std::string plo_range_syntax_help() {
  std::string out =
      "PLO range syntax:\n"
      "  Patterns: ranks (A..2), sets ([A-T], [AKQ]), rank vars (R O N P), wildcard (*), suits (s h d c),\n"
      "            suit vars (w x y z). Note: a rank variable may equal a member of a rank set.\n"
      "  Operators: , (union; last matching term sets weight), : (intersection), ! (exclusion), @w (weight 0..100%).\n"
      "  Top-%: 15%, 5%-15%, 15%plo4_eq_v1 (percentages take whole suit-isomorphism classes, so counts may fall "
      "slightly short).\n"
      "  Macros:\n";
  for (const auto& m : plo_macro_help()) {
    out += "    " + m.macro + " (" + m.expansion + "): " + m.description + "\n";
  }
  return out;
}

std::string top2s_cell_label(int cls) {
  if (cls < 0 || cls >= kNumClasses) return "";
  const int row = cls / 13, col = cls % 13;
  const int hi = 12 - std::min(row, col);
  const int lo = 12 - std::max(row, col);
  return std::string{rank_char(hi), rank_char(lo)};
}

std::string top2s_cell_tip(int cls) {
  if (cls < 0 || cls >= kNumClasses) return "";
  const int row = cls / 13, col = cls % 13;
  const std::string lbl = top2s_cell_label(cls);
  if (row == col) return lbl;
  return row < col ? lbl + ", top card suited" : lbl + ", top card unsuited";
}

std::string top2s_cell_pattern(int cls, std::string_view variant) {
  if (cls < 0 || cls >= kNumClasses) return "";
  const int k = hand_cards_for_variant(variant);
  const int row = cls / 13, col = cls % 13;
  const int hi_r = 12 - std::min(row, col);
  const int lo_r = 12 - std::max(row, col);
  const char r1 = rank_char(hi_r);
  const char r2 = rank_char(lo_r);
  const std::string stars(size_t(std::max(0, k - 2)), '*');

  std::string pat;
  pat += r1;
  pat += r2;
  pat += stars;
  if (row == col) {
    // Diagonal: pair of hi_r, no card higher than hi_r.
    if (hi_r < 12) pat += "!" + rank_range_token(12, hi_r + 1);
    return pat;
  }
  // Off-diagonal: single hi_r + at least one lo_r, no higher rank, no rank strictly between hi_r and lo_r.
  pat += "!";
  pat += r1;
  pat += r1;
  if (hi_r < 12) pat += "!" + rank_range_token(12, hi_r + 1);
  if (hi_r > lo_r + 1) pat += "!" + rank_range_token(hi_r - 1, lo_r + 1);
  // Upper right (row < col): top card hi_r has a suit-mate (`R1xx`); lower left: no suit-mate (`!R1xx`).
  pat += (row < col) ? ":" : "!";
  pat += r1;
  pat += "xx";
  return pat;
}

int count_plo_range_terms(std::string_view text) {
  const std::string t = trim(text);
  if (t.empty()) return 0;
  int terms = 1;
  int paren = 0, bracket = 0;
  for (const char c : t) {
    if (c == '(')
      ++paren;
    else if (c == ')' && paren > 0)
      --paren;
    else if (c == '[')
      ++bracket;
    else if (c == ']' && bracket > 0)
      --bracket;
    else if (c == ',' && paren == 0 && bracket == 0)
      ++terms;
  }
  return terms;
}

// ---- RFC 4648 standard base64 with '=' padding -------------------------------------------------------------

std::string base64_encode(std::span<const uint8_t> raw) {
  static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((raw.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= raw.size()) {
    const uint32_t v = (uint32_t(raw[i]) << 16) | (uint32_t(raw[i + 1]) << 8) | uint32_t(raw[i + 2]);
    out += kTab[(v >> 18) & 63];
    out += kTab[(v >> 12) & 63];
    out += kTab[(v >> 6) & 63];
    out += kTab[v & 63];
    i += 3;
  }
  if (i < raw.size()) {
    const uint32_t b0 = raw[i];
    const uint32_t b1 = (i + 1 < raw.size()) ? raw[i + 1] : 0u;
    const uint32_t v = (b0 << 16) | (b1 << 8);
    out += kTab[(v >> 18) & 63];
    out += kTab[(v >> 12) & 63];
    out += (i + 1 < raw.size()) ? kTab[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view b64) {
  auto dec = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::vector<uint8_t> out;
  out.reserve((b64.size() / 4) * 3);
  uint32_t buf = 0;
  int bits = 0;
  for (const char c : b64) {
    if (std::isspace(static_cast<unsigned char>(c))) continue;
    if (c == '=') break;
    const int v = dec(c);
    if (v < 0) return std::nullopt;
    buf = (buf << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(uint8_t((buf >> bits) & 0xFFu));
    }
  }
  return out;
}

// ---- PloRangeSheet -----------------------------------------------------------------------------------------

PloRangeSheet::PloRangeSheet(int seat, std::string title, std::string variant, const std::string& text,
                             std::vector<int32_t> board, const std::string& other_text, std::string other_label,
                             bool read_only_node_weights, std::string read_only_reason)
    : seat_(seat),
      title_(std::move(title)),
      variant_(variant.empty() ? "plo4" : std::move(variant)),
      board_(std::move(board)),
      board_mask_(gs::app::board_mask(board_)),
      text_(normalize_suit_symbols(text)),
      opened_text_(text_),
      other_text_(normalize_suit_symbols(other_text)),
      other_opened_(other_text_),
      other_label_(std::move(other_label)),
      space_size_(binom52_u64(hand_cards_for_variant(variant_))),
      rankings_(gs::api::rankings(variant_)),
      read_only_node_weights_(read_only_node_weights),
      opened_read_only_node_weights_(read_only_node_weights),
      read_only_reason_(std::move(read_only_reason)) {
  // Detect JSON range_weights encoding if passed directly as text.
  const std::string tr = trim(text_);
  if (tr.starts_with("{")) {
    const Json j = Json::parse(tr, nullptr, false);
    if (j.is_object() && j.contains("encoding") && j["encoding"].is_string()) {
      const std::string enc = j["encoding"].get<std::string>();
      if (enc == "iso_f32_b64" && j.contains("data") && j["data"].is_string()) {
        stored_as_weights_ = true;
        opened_stored_as_weights_ = true;
        weights_b64_ = j["data"].get<std::string>();
        opened_weights_b64_ = weights_b64_;
        text_.clear();
        opened_text_.clear();
      } else if (enc == "hands_u16_zstd_b64") {
        read_only_node_weights_ = true;
        opened_read_only_node_weights_ = true;
        text_.clear();
        opened_text_.clear();
      }
    }
  }
  reevaluate();
}

PloRangeSheet::~PloRangeSheet() {
  alive_->store(false);
  eval_epoch_->fetch_add(1);
  worker_.reset();
}

void PloRangeSheet::enable_async(UiPoster post, std::function<void()> on_changed) {
  post_ = std::move(post);
  on_changed_ = std::move(on_changed);
  if (!worker_) worker_ = std::make_unique<QueryWorker>();
  async_enabled_ = static_cast<bool>(post_);
}

void PloRangeSheet::flush_eval() {
  if (!count_dirty_ && !count_pending_) return;
  count_dirty_ = false;
  count_pending_ = false;
  counting_shown_ = false;
  eval_epoch_->fetch_add(1);
  reevaluate();
}

void PloRangeSheet::reevaluate_fast_and_schedule() {
  if (!async_enabled_ || read_only_node_weights_ || stored_as_weights_) {
    reevaluate();
    return;
  }
  const std::string tr = trim(text_);
  if (tr.empty()) {
    count_dirty_ = false;
    count_pending_ = false;
    counting_shown_ = false;
    eval_epoch_->fetch_add(1);
    reevaluate();
    return;
  }
  // Instant parse-only check (≤ 0.05 ms) on UI thread for live error underline & warnings.
  error_prefix_.clear();
  error_span_.clear();
  warnings_.clear();
  const gs::api::HandFilterCheck chk = gs::api::check_hand_filter(variant_, "{" + text_ + "}");
  for (const auto& d : chk.diagnostics)
    if (d.severity == 1) warnings_.push_back(d);
  if (!chk.status.ok()) {
    count_dirty_ = false;
    count_pending_ = false;
    counting_shown_ = false;
    eval_epoch_->fetch_add(1);
    text_check_.state = FieldState::kError;
    text_check_.message = chk.status.message;
    text_check_.summary = "0 hands";
    text_check_.tip.clear();
    text_check_.error_pos = -1;
    text_check_.error_len = 0;
    for (const auto& d : chk.diagnostics) {
      if (d.severity >= 2) {
        text_check_.error_pos = std::max<int32_t>(0, d.offset - 1);
        text_check_.error_len = std::max<int32_t>(1, d.length);
        break;
      }
    }
    const auto [pre, sp] = error_span_strings(text_, text_check_.error_pos, text_check_.error_len);
    error_prefix_ = pre;
    error_span_ = sp;
    return;
  }
  std::string norm_expr = chk.normalized;
  if (norm_expr.size() >= 2 && norm_expr.front() == '{' && norm_expr.back() == '}')
    norm_expr = norm_expr.substr(1, norm_expr.size() - 2);
  normalized_ = norm_expr;
  text_check_.state = warnings_.empty() ? FieldState::kOk : FieldState::kWarning;
  text_check_.message = warnings_.empty() ? "" : warnings_.front().message;
  text_check_.tip = interpreted_as();
  text_check_.error_pos = -1;
  text_check_.error_len = 0;
  // Schedule off-thread evaluation after 150 ms debounce (plo_ui.md §6.3).
  count_dirty_ = true;
  counting_shown_ = false;
  dirty_since_ = Clock::now();
  pending_eval_text_ = text_;
}

bool PloRangeSheet::tick(Clock::time_point now) {
  if (!async_enabled_ || !worker_) return false;
  bool changed = false;
  if (count_pending_ && !counting_shown_ &&
      std::chrono::duration_cast<std::chrono::milliseconds>(now - submitted_at_).count() >= 300) {
    counting_shown_ = true;
    text_check_.summary = "counting…";
    if (on_changed_) on_changed_();
    changed = true;
  }
  if (!count_dirty_) return changed;
  if (std::chrono::duration_cast<std::chrono::milliseconds>(now - dirty_since_).count() < 150) return changed;
  count_dirty_ = false;
  count_pending_ = true;
  counting_shown_ = false;
  submitted_at_ = now;
  const uint64_t ep = eval_epoch_->fetch_add(1) + 1;
  const std::string var = variant_;
  const std::string txt = pending_eval_text_;
  const std::vector<int32_t> bd = board_;
  const CardMask bm = board_mask_;
  auto alive = alive_;
  auto ep_atom = eval_epoch_;
  auto post = post_;
  worker_->submit([this, alive, ep_atom, post, ep, var, txt, bd, bm] {
    if (!alive->load() || ep_atom->load() != ep) return;
    if (var == "plo4") {
      gs::api::HandRangeParse rp = gs::api::parse_hand_range(var, txt);
      if (!alive->load() || ep_atom->load() != ep) return;
      uint64_t live = 0;
      double live_w = 0.0;
      if (rp.status.ok() && rp.weights.size() == Plo4Table::kCount) {
        const auto& tbl = plo4_table();
        for (uint32_t i = 0; i < Plo4Table::kCount; ++i) {
          if (rp.weights[i] > 0.0f && !(tbl.mask[i] & bm)) {
            ++live;
            live_w += double(rp.weights[i]);
          }
        }
      }
      post([this, alive, ep_atom, ep, rp = std::move(rp), live, live_w]() mutable {
        if (!alive->load() || ep_atom->load() != ep) return;
        count_pending_ = false;
        counting_shown_ = false;
        warnings_.clear();
        for (const auto& d : rp.diagnostics)
          if (d.severity == 1) warnings_.push_back(d);
        if (!rp.status.ok()) {
          text_check_.state = FieldState::kError;
          text_check_.message = rp.status.message;
          text_check_.summary = "0 hands";
          dense_weights_.clear();
          hands_matched_ = live_hands_ = 0;
          hands_weighted_ = live_weighted_ = hands_pct_ = 0.0;
        } else {
          normalized_ = rp.normalized;
          dense_weights_ = std::move(rp.weights);
          hands_matched_ = rp.hands_matched;
          hands_weighted_ = rp.hands_weighted;
          hands_pct_ = space_size_ > 0 ? 100.0 * hands_weighted_ / double(space_size_) : 0.0;
          live_hands_ = live;
          live_weighted_ = live_w;
          text_check_.state = warnings_.empty() ? FieldState::kOk : FieldState::kWarning;
          text_check_.message = warnings_.empty() ? "" : warnings_.front().message;
          text_check_.summary = counts_readout();
          text_check_.tip = interpreted_as();
        }
        rebuild_grid_and_tree();
        if (on_changed_) on_changed_();
      });
    } else {
      gs::api::HandCount hc = gs::api::count_hands(var, txt, bd);
      if (!alive->load() || ep_atom->load() != ep) return;
      post([this, alive, ep_atom, ep, hc = std::move(hc)]() mutable {
        if (!alive->load() || ep_atom->load() != ep) return;
        count_pending_ = false;
        counting_shown_ = false;
        warnings_.clear();
        for (const auto& d : hc.diagnostics)
          if (d.severity == 1) warnings_.push_back(d);
        if (!hc.status.ok()) {
          text_check_.state = FieldState::kError;
          text_check_.message = hc.status.message;
          text_check_.summary = "0 hands";
          hands_matched_ = live_hands_ = 0;
          hands_weighted_ = live_weighted_ = hands_pct_ = 0.0;
        } else {
          normalized_ = hc.normalized;
          hands_matched_ = hc.hands;
          hands_weighted_ = hc.weighted;
          hands_pct_ = space_size_ > 0 ? 100.0 * hands_weighted_ / double(space_size_) : 0.0;
          live_hands_ = hc.live;
          live_weighted_ = hc.live_weighted;
          text_check_.state = warnings_.empty() ? FieldState::kOk : FieldState::kWarning;
          text_check_.message = warnings_.empty() ? "" : warnings_.front().message;
          text_check_.summary = counts_readout();
          text_check_.tip = interpreted_as();
        }
        rebuild_grid_and_tree();
        if (on_changed_) on_changed_();
      });
    }
  });
  return true;
}

PloRangeSheet::Snapshot PloRangeSheet::capture() const {
  return {text_, other_text_, stored_as_weights_, weights_b64_, read_only_node_weights_,
          top_from_, top_to_, from_to_mode_};
}

void PloRangeSheet::restore(const Snapshot& s) {
  text_ = s.text;
  other_text_ = s.other_text;
  stored_as_weights_ = s.stored_as_weights;
  weights_b64_ = s.weights_b64;
  read_only_node_weights_ = s.read_only_node_weights;
  top_from_ = s.top_from;
  top_to_ = s.top_to;
  from_to_mode_ = s.from_to;
  ++text_rev_;
  reevaluate();
}

void PloRangeSheet::commit_change(const Snapshot& before, const std::string& label) {
  const Snapshot after = capture();
  undo_.push(label, [this, before] { restore(before); }, [this, after] { restore(after); });
}

void PloRangeSheet::reevaluate() {
  normalized_.clear();
  error_prefix_.clear();
  error_span_.clear();
  warnings_.clear();
  dense_weights_.clear();
  hands_matched_ = 0;
  hands_weighted_ = 0.0;
  hands_pct_ = 0.0;
  live_hands_ = 0;
  live_weighted_ = 0.0;

  if (read_only_node_weights_) {
    text_check_ = {FieldState::kInfo, weights_notice(), weights_notice(), "", -1, 0};
    rebuild_grid_and_tree();
    return;
  }

  if (stored_as_weights_) {
    if (variant_ == "plo4") {
      if (const auto raw = base64_decode(weights_b64_);
          raw && raw->size() == kPlo4IsoClasses * sizeof(float)) {
        const auto& tbl = plo4_table();
        dense_weights_.assign(Plo4Table::kCount, 0.0f);
        std::array<float, kPlo4IsoClasses> cls_w{};
        std::memcpy(cls_w.data(), raw->data(), raw->size());
        for (uint32_t i = 0; i < Plo4Table::kCount; ++i) {
          const float w = std::clamp(cls_w[tbl.iso[i]], 0.0f, 1.0f);
          dense_weights_[i] = w;
          if (w > 0.0f) {
            ++hands_matched_;
            hands_weighted_ += double(w);
            if (!(tbl.mask[i] & board_mask_)) {
              ++live_hands_;
              live_weighted_ += double(w);
            }
          }
        }
        hands_pct_ = space_size_ > 0 ? 100.0 * hands_weighted_ / double(space_size_) : 0.0;
      }
    }
    text_check_ = {FieldState::kOk, "", counts_readout(), weights_notice(), -1, 0};
    rebuild_grid_and_tree();
    return;
  }

  const std::string tr = trim(text_);
  if (tr.empty()) {
    text_check_ = {FieldState::kEmpty, "", "0 hands", "", -1, 0};
    rebuild_grid_and_tree();
    return;
  }

  if (variant_ == "plo4") {
    const gs::api::HandRangeParse rp = gs::api::parse_hand_range(variant_, text_);
    warnings_.clear();
    for (const auto& d : rp.diagnostics)
      if (d.severity == 1) warnings_.push_back(d);
    if (!rp.status.ok()) {
      text_check_.state = FieldState::kError;
      text_check_.message = rp.status.message;
      text_check_.summary = "0 hands";
      text_check_.tip.clear();
      text_check_.error_pos = -1;
      text_check_.error_len = 0;
      for (const auto& d : rp.diagnostics) {
        if (d.severity >= 2) {
          text_check_.error_pos = d.offset;
          text_check_.error_len = d.length;
          break;
        }
      }
      const auto [pre, sp] = error_span_strings(text_, text_check_.error_pos, text_check_.error_len);
      error_prefix_ = pre;
      error_span_ = sp;
      rebuild_grid_and_tree();
      return;
    }
    normalized_ = rp.normalized;
    dense_weights_ = rp.weights;
    hands_matched_ = rp.hands_matched;
    hands_weighted_ = rp.hands_weighted;
    hands_pct_ = space_size_ > 0 ? 100.0 * hands_weighted_ / double(space_size_) : 0.0;
    const auto& tbl = plo4_table();
    if (dense_weights_.size() == Plo4Table::kCount) {
      for (uint32_t i = 0; i < Plo4Table::kCount; ++i) {
        const float w = dense_weights_[i];
        if (w > 0.0f && !(tbl.mask[i] & board_mask_)) {
          ++live_hands_;
          live_weighted_ += double(w);
        }
      }
    }
    text_check_.state = warnings_.empty() ? FieldState::kOk : FieldState::kWarning;
    text_check_.message = warnings_.empty() ? "" : warnings_.front().message;
    text_check_.summary = counts_readout();
    text_check_.tip = interpreted_as();
    text_check_.error_pos = -1;
    text_check_.error_len = 0;
    rebuild_grid_and_tree();
    return;
  }

  // PLO5 / PLO6: use count_hands(variant, text, board) without allocating dense multi-million arrays.
  const gs::api::HandCount hc = gs::api::count_hands(variant_, text_, board_);
  for (const auto& d : hc.diagnostics)
    if (d.severity == 1) warnings_.push_back(d);
  if (!hc.status.ok()) {
    text_check_.state = FieldState::kError;
    text_check_.message = hc.status.message;
    text_check_.summary = "0 hands";
    text_check_.tip.clear();
    text_check_.error_pos = -1;
    text_check_.error_len = 0;
    for (const auto& d : hc.diagnostics) {
      if (d.severity >= 2) {
        text_check_.error_pos = d.offset;
        text_check_.error_len = d.length;
        break;
      }
    }
    const auto [pre, sp] = error_span_strings(text_, text_check_.error_pos, text_check_.error_len);
    error_prefix_ = pre;
    error_span_ = sp;
    rebuild_grid_and_tree();
    return;
  }
  normalized_ = hc.normalized;
  hands_matched_ = hc.hands;
  hands_weighted_ = hc.weighted;
  hands_pct_ = space_size_ > 0 ? 100.0 * hands_weighted_ / double(space_size_) : 0.0;
  live_hands_ = hc.live;
  live_weighted_ = hc.live_weighted;
  text_check_.state = warnings_.empty() ? FieldState::kOk : FieldState::kWarning;
  text_check_.message = warnings_.empty() ? "" : warnings_.front().message;
  text_check_.summary = counts_readout();
  text_check_.tip = interpreted_as();
  text_check_.error_pos = -1;
  text_check_.error_len = 0;
  rebuild_grid_and_tree();
}

void PloRangeSheet::rebuild_grid_and_tree() {
  std::array<uint32_t, kNumClasses> cell_live{};
  std::array<double, kNumClasses> cell_w{};
  std::array<uint32_t, 5> pair_tot{};
  std::array<double, 5> pair_w{};
  std::array<std::array<uint32_t, 5>, 5> ps_tot{};
  std::array<std::array<double, 5>, 5> ps_w{};

  if (variant_ == "plo4") {
    const auto& tbl = plo4_table();
    const bool has_w = dense_weights_.size() == Plo4Table::kCount;
    for (uint32_t i = 0; i < Plo4Table::kCount; ++i) {
      const bool live = !(tbl.mask[i] & board_mask_);
      const float w = has_w ? dense_weights_[i] : 0.0f;
      if (live) {
        const int cls = tbl.top2s[i];
        ++cell_live[size_t(cls)];
        cell_w[size_t(cls)] += double(w);
      }
      const int p = tbl.pair[i];
      const int s = tbl.suits[i];
      ++pair_tot[size_t(p)];
      pair_w[size_t(p)] += double(w);
      ++ps_tot[size_t(p)][size_t(s)];
      ps_w[size_t(p)][size_t(s)] += double(w);
    }
  }

  for (int cls = 0; cls < kNumClasses; ++cls) {
    PloGridCell& c = cells_[size_t(cls)];
    c.cls = cls;
    c.label = top2s_cell_label(cls);
    c.tip = top2s_cell_tip(cls);
    if (variant_ == "plo4") {
      c.blocked = cell_live[size_t(cls)] == 0;
      c.weight = c.blocked ? 0.0f : float(std::clamp(cell_w[size_t(cls)] / double(cell_live[size_t(cls)]), 0.0, 1.0));
    } else {
      c.blocked = false;
      c.weight = 0.0f;
    }
    if (c.blocked)
      c.text.clear();
    else if (c.weight > 0.004f)
      c.text = NumberFormat::fixed(double(c.weight), 2);
    else
      c.text.clear();
    c.description = c.tip + (c.weight > 0 ? ", weight " + NumberFormat::percent(c.weight, 0) : ", empty");
  }

  // Build Class tree rows: Pairs -> Suits (when expanded).
  class_rows_.clear();
  auto is_expanded = [&](const std::string& key) {
    return std::find(expanded_keys_.begin(), expanded_keys_.end(), key) != expanded_keys_.end();
  };
  const double total_w = hands_weighted_ > 0 ? hands_weighted_ : 0.0;
  const auto srows = variant_suit_rows(variant_);
  for (const int pi : kPairDisplayOrder) {
    const uint32_t tot = pair_tot[size_t(pi)];
    if (variant_ == "plo4" && tot == 0) continue;
    const std::string pkey = std::string("pair:") + kPairMeta[size_t(pi)].key;
    const std::string ppat = variant_pair_pattern(pi, variant_);
    const bool exp = is_expanded(pkey);
    PloClassTreeRow pr;
    pr.key = pkey;
    pr.label = kPairMeta[size_t(pi)].label;
    pr.pattern = ppat;
    pr.depth = 0;
    pr.expandable = true;
    pr.expanded = exp;
    pr.total_hands = tot;
    pr.weighted_hands = pair_w[size_t(pi)];
    pr.mean_weight = tot > 0 ? float(std::clamp(pr.weighted_hands / double(tot), 0.0, 1.0)) : 0.0f;
    pr.share_pct = total_w > 0 ? 100.0 * pr.weighted_hands / total_w : 0.0;
    class_rows_.push_back(std::move(pr));

    if (exp) {
      for (const auto& srow : srows) {
        const uint32_t stot = srow.suit_idx < 5 ? ps_tot[size_t(pi)][size_t(srow.suit_idx)] : 0u;
        if (variant_ == "plo4" && stot == 0) continue;
        PloClassTreeRow sr;
        sr.key = pkey + "/suits:" + srow.key;
        sr.label = srow.label;
        sr.pattern = "(" + ppat + "):" + srow.pattern;
        sr.depth = 1;
        sr.expandable = false;
        sr.expanded = false;
        sr.total_hands = stot;
        sr.weighted_hands = srow.suit_idx < 5 ? ps_w[size_t(pi)][size_t(srow.suit_idx)] : 0.0;
        sr.mean_weight = stot > 0 ? float(std::clamp(sr.weighted_hands / double(stot), 0.0, 1.0)) : 0.0f;
        sr.share_pct = total_w > 0 ? 100.0 * sr.weighted_hands / total_w : 0.0;
        class_rows_.push_back(std::move(sr));
      }
    }
  }
}

std::string PloRangeSheet::format_paint_term(int cls, float w) const {
  std::string pat = top2s_cell_pattern(cls, variant_);
  if (pat.empty()) return "";
  const std::string sc = plo_suit_class_expr(suit_classes_, variant_);
  std::string expr = pat;
  if (!sc.empty()) {
    const bool sc_union = sc.find(',') != std::string::npos;
    expr = "(" + expr + "):" + (sc_union ? "(" + sc + ")" : sc);
  }
  const int pct = int(std::llround(std::clamp(double(w), 0.0, 1.0) * 100.0));
  if (pct < 100) {
    const bool needs_parens = expr.find('!') != std::string::npos || expr.find(':') != std::string::npos ||
                              expr.find(',') != std::string::npos;
    if (needs_parens && !(expr.front() == '(' && expr.back() == ')')) expr = "(" + expr + ")";
    expr += "@" + std::to_string(pct);
  }
  return expr;
}

void PloRangeSheet::update_stroke_cells(int cls) {
  if (cls < 0 || cls >= kNumClasses) return;
  if (stroke_rect_ && stroke_anchor_ >= 0) {
    const int r0 = stroke_anchor_ / 13, c0 = stroke_anchor_ % 13;
    const int r1 = cls / 13, c1 = cls % 13;
    stroke_touched_.clear();
    for (int r = std::min(r0, r1); r <= std::max(r0, r1); ++r)
      for (int c = std::min(c0, c1); c <= std::max(c0, c1); ++c) stroke_touched_.push_back(r * 13 + c);
  } else {
    if (std::find(stroke_touched_.begin(), stroke_touched_.end(), cls) == stroke_touched_.end())
      stroke_touched_.push_back(cls);
  }
}

bool PloRangeSheet::press(int cls, bool erase, bool rect) {
  if (cls < 0 || cls >= kNumClasses || read_only_node_weights_ || stored_as_weights_) return false;
  end_text();
  end_slider();
  stroking_ = true;
  stroke_erase_ = erase;
  stroke_rect_ = rect;
  stroke_anchor_ = cls;
  stroke_touched_.clear();
  update_stroke_cells(cls);
  return true;
}

bool PloRangeSheet::drag(int cls) {
  if (!stroking_ || cls < 0 || cls >= kNumClasses) return false;
  update_stroke_cells(cls);
  return true;
}

bool PloRangeSheet::release() {
  if (!stroking_) return false;
  stroking_ = false;
  if (stroke_touched_.empty()) return false;
  const Snapshot before = capture();
  const float w = stroke_erase_ ? 0.0f : brush_;
  std::string appended;
  for (const int cls : stroke_touched_) {
    const std::string term = format_paint_term(cls, w);
    if (term.empty()) continue;
    if (!appended.empty()) appended += ", ";
    appended += term;
  }
  stroke_touched_.clear();
  if (appended.empty()) return false;
  const std::string cur = trim(text_);
  text_ = cur.empty() ? appended : (cur + ", " + appended);
  ++text_rev_;
  reevaluate();
  commit_change(before, stroke_erase_ ? "Erase Cells" : "Paint Cells");
  return true;
}

bool PloRangeSheet::key_paint(int cls, bool erase) {
  if (!press(cls, erase, false)) return false;
  return release();
}

void PloRangeSheet::toggle_suit_class(PloSuitChip chip, bool solo) {
  FilterSet f;
  f.suit_classes = suit_classes_;
  suit_classes_ = toggled_suit_class(f, chip, solo, variant_).suit_classes;
}

void PloRangeSheet::set_brush(float w) { brush_ = std::clamp(w, 0.0f, 1.0f); }

bool PloRangeSheet::brush_preset(int index) {
  static constexpr std::array<float, 5> kPresets = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};
  if (index < 0 || index >= 5) return false;
  brush_ = kPresets[size_t(index)];
  return true;
}

void PloRangeSheet::step_brush(int direction) {
  const double next = std::round((double(brush_) + double(direction) * 0.05) * 100.0) / 100.0;
  brush_ = float(std::clamp(next, 0.0, 1.0));
}

bool PloRangeSheet::set_brush_text(const std::string& text) {
  std::string s = trim(text);
  if (s.empty()) return false;
  bool pct = false;
  if (s.back() == '%') {
    pct = true;
    s.pop_back();
    s = trim(s);
  }
  double v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size() || !std::isfinite(v) || v < 0) return false;
  if (pct || v > 1.0) v /= 100.0;
  brush_ = float(std::clamp(v, 0.0, 1.0));
  return true;
}

std::string PloRangeSheet::brush_field_text() const {
  const double v = std::round(double(brush_) * 100.0) / 100.0;
  if (v <= 0.0) return "0";
  if (v >= 1.0) return "1";
  std::string s = NumberFormat::fixed(v, 2);
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s;
}

bool PloRangeSheet::toggle_class_expand(int row) {
  if (row < 0 || size_t(row) >= class_rows_.size() || !class_rows_[size_t(row)].expandable) return false;
  const std::string key = class_rows_[size_t(row)].key;
  const auto it = std::find(expanded_keys_.begin(), expanded_keys_.end(), key);
  if (it != expanded_keys_.end())
    expanded_keys_.erase(it);
  else
    expanded_keys_.push_back(key);
  rebuild_grid_and_tree();
  return true;
}

bool PloRangeSheet::set_class_row_weight(int row, float w) {
  if (row < 0 || size_t(row) >= class_rows_.size() || read_only_node_weights_ || stored_as_weights_) return false;
  end_text();
  end_slider();
  const std::string& pat = class_rows_[size_t(row)].pattern;
  if (pat.empty()) return false;
  const Snapshot before = capture();
  const int pct = int(std::llround(std::clamp(double(w), 0.0, 1.0) * 100.0));
  std::string term = "(" + pat + ")";
  if (pct < 100) term += "@" + std::to_string(pct);
  const std::string cur = trim(text_);
  text_ = cur.empty() ? term : (cur + ", " + term);
  ++text_rev_;
  reevaluate();
  commit_change(before, "Set " + class_rows_[size_t(row)].label + " Weight");
  return true;
}

FieldCheck PloRangeSheet::set_text(const std::string& text) {
  end_slider();
  if (!text_before_) text_before_ = capture();
  converted_suits_ = false;
  std::string norm = normalize_suit_symbols(text, &converted_suits_);
  // Typing replaces stored weights or read-only node weights (plo_ui.md §6.4).
  if (stored_as_weights_ || read_only_node_weights_) {
    stored_as_weights_ = false;
    weights_b64_.clear();
    read_only_node_weights_ = false;
  }
  text_ = std::move(norm);
  if (converted_suits_) ++text_rev_;
  reevaluate_fast_and_schedule();
  return text_check_;
}

void PloRangeSheet::end_text() {
  if (!text_before_) return;
  const Snapshot before = *text_before_;
  text_before_.reset();
  if (before.text != text_ || before.stored_as_weights != stored_as_weights_ ||
      before.read_only_node_weights != read_only_node_weights_) {
    commit_change(before, "Edit Range Text");
  }
}

std::string PloRangeSheet::counts_readout() const {
  if (read_only_node_weights_) return weights_notice();
  const std::string h = NumberFormat::thousands(int64_t(std::llround(hands_weighted_))) + " hands (" +
                        NumberFormat::fixed(hands_pct_, 1) + "%)";
  if (board_.empty()) return h;
  return h + " · " + NumberFormat::thousands(int64_t(std::llround(live_weighted_))) + " live on " +
         format_board(board_);
}

std::string PloRangeSheet::interpreted_as() const {
  if (normalized_.empty() || normalized_ == trim(text_)) return "";
  return "Interpreted as " + normalized_;
}

std::string PloRangeSheet::ranking_disabled_reason() const {
  return rankings_.empty() ? "No hand ranking is available for this variant." : "";
}

bool PloRangeSheet::set_ranking_index(int index) {
  if (index < 0 || size_t(index) >= rankings_.size()) return false;
  ranking_index_ = index;
  return true;
}

std::string PloRangeSheet::ranking_noise_note() const {
  if (rankings_.empty() || ranking_index_ < 0 || size_t(ranking_index_) >= rankings_.size()) return "";
  const double se_pct = rankings_[size_t(ranking_index_)].approx_stderr * 100.0;
  if (se_pct > 0.0) {
    return "Classes near the cut are ordered by sampling noise (±" + NumberFormat::fixed(se_pct, 1) + "%).";
  }
  return "Classes near the cut are ordered by sampling noise (±0.2%).";
}

void PloRangeSheet::set_from_to_mode(bool on) {
  from_to_mode_ = on;
  if (!on) top_from_ = 0.0;
}

std::string PloRangeSheet::top_from_text() const { return pct_plain(top_from_); }
std::string PloRangeSheet::top_to_text() const { return pct_plain(top_to_); }

std::string PloRangeSheet::format_top_expr(double from_pct, double to_pct) const {
  const std::string rk =
      (!rankings_.empty() && ranking_index_ >= 0 && size_t(ranking_index_) < rankings_.size())
          ? rankings_[size_t(ranking_index_)].name
          : "";
  const double lo = std::clamp(from_pct, 0.0, 100.0);
  const double hi = std::clamp(to_pct, lo, 100.0);
  std::string expr;
  if (lo <= 1e-6) {
    expr = pct_plain(hi) + "%" + rk;
  } else {
    expr = pct_plain(lo) + "%-" + pct_plain(hi) + "%" + rk;
  }
  const int w_pct = int(std::llround(std::clamp(double(brush_), 0.0, 1.0) * 100.0));
  if (w_pct < 100) expr += "@" + std::to_string(w_pct);
  return expr;
}

void PloRangeSheet::set_top_range(double from_pct, double to_pct, bool coalesce) {
  if (rankings_.empty()) return;
  end_text();
  if (!slider_before_) slider_before_ = capture();
  top_from_ = std::clamp(from_pct, 0.0, 100.0);
  top_to_ = std::clamp(to_pct, top_from_, 100.0);
  stored_as_weights_ = false;
  weights_b64_.clear();
  read_only_node_weights_ = false;
  if (top_to_ <= top_from_ + 1e-6 && top_to_ <= 1e-6) {
    text_.clear();
  } else {
    text_ = format_top_expr(top_from_, top_to_);
  }
  ++text_rev_;
  reevaluate();
  if (!coalesce) end_slider();
}

void PloRangeSheet::end_slider() {
  if (!slider_before_) return;
  const Snapshot before = *slider_before_;
  slider_before_.reset();
  if (before.text != text_ || before.stored_as_weights != stored_as_weights_) {
    commit_change(before, from_to_mode_ ? "Set Top Range Band" : "Set Top % Range");
  }
}

void PloRangeSheet::step_top(bool is_from, int direction) {
  if (rankings_.empty()) return;
  if (is_from)
    set_top_range(std::clamp(top_from_ + double(direction), 0.0, top_to_), top_to_, false);
  else
    set_top_range(top_from_, std::clamp(top_to_ + double(direction), top_from_, 100.0), false);
}

bool PloRangeSheet::set_top_text(bool is_from, const std::string& text) {
  if (rankings_.empty()) return false;
  std::string s = trim(text);
  if (!s.empty() && s.back() == '%') s.pop_back();
  s = trim(s);
  double v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size() || !std::isfinite(v)) return false;
  v = std::clamp(v, 0.0, 100.0);
  if (is_from)
    set_top_range(std::min(v, top_to_), top_to_, false);
  else
    set_top_range(top_from_, std::max(v, top_from_), false);
  return true;
}

bool PloRangeSheet::can_simplify() const {
  return !read_only_node_weights_ && !stored_as_weights_ && !normalized_.empty() && normalized_ != text_;
}

bool PloRangeSheet::simplify() {
  if (!can_simplify()) return false;
  end_text();
  end_slider();
  const Snapshot before = capture();
  text_ = normalized_;
  ++text_rev_;
  reevaluate();
  commit_change(before, "Simplify Range");
  return true;
}

int PloRangeSheet::term_count() const { return count_plo_range_terms(text_); }

bool PloRangeSheet::offer_store_as_weights() const {
  if (stored_as_weights_ || read_only_node_weights_ || variant_ != "plo4") return false;
  if (dense_weights_.size() != Plo4Table::kCount) return false;
  return term_count() > kStoreWeightsTermThreshold || text_.size() > kStoreWeightsCharThreshold;
}

bool PloRangeSheet::store_as_weights() {
  if (variant_ != "plo4" || dense_weights_.size() != Plo4Table::kCount) return false;
  end_text();
  end_slider();
  const Snapshot before = capture();
  const auto& tbl = plo4_table();
  std::array<double, kPlo4IsoClasses> sum{};
  std::array<uint32_t, kPlo4IsoClasses> cnt{};
  for (uint32_t i = 0; i < Plo4Table::kCount; ++i) {
    const uint16_t c = tbl.iso[i];
    sum[c] += double(dense_weights_[i]);
    ++cnt[c];
  }
  std::array<float, kPlo4IsoClasses> cls_w{};
  for (size_t c = 0; c < kPlo4IsoClasses; ++c)
    cls_w[c] = cnt[c] > 0 ? float(std::clamp(sum[c] / double(cnt[c]), 0.0, 1.0)) : 0.0f;

  // Little-endian f32[16432] = 65,728 bytes (docs/design/plo.md §3.7).
  std::vector<uint8_t> bytes(kPlo4IsoClasses * sizeof(float));
  std::memcpy(bytes.data(), cls_w.data(), bytes.size());
  weights_b64_ = base64_encode(bytes);
  stored_as_weights_ = true;
  read_only_node_weights_ = false;
  text_.clear();
  ++text_rev_;
  reevaluate();
  commit_change(before, "Store as Weights");
  return true;
}

std::string PloRangeSheet::weights_notice() const {
  if (read_only_node_weights_)
    return read_only_reason_.empty() ? "Weights from a solved node; type a range to replace them." : read_only_reason_;
  if (stored_as_weights_) return "Custom weights over 16,432 classes · type to replace";
  return "";
}

bool PloRangeSheet::select_all() {
  end_text();
  end_slider();
  const Snapshot before = capture();
  const std::string all(size_t(hand_cards_for_variant(variant_)), '*');
  if (!stored_as_weights_ && !read_only_node_weights_ && trim(text_) == all) return false;
  stored_as_weights_ = false;
  weights_b64_.clear();
  read_only_node_weights_ = false;
  text_ = all;
  ++text_rev_;
  reevaluate();
  commit_change(before, "Select All");
  return true;
}

bool PloRangeSheet::clear() {
  end_text();
  end_slider();
  const Snapshot before = capture();
  if (!stored_as_weights_ && !read_only_node_weights_ && trim(text_).empty()) return false;
  stored_as_weights_ = false;
  weights_b64_.clear();
  read_only_node_weights_ = false;
  text_.clear();
  ++text_rev_;
  reevaluate();
  commit_change(before, "Clear Range");
  return true;
}

bool PloRangeSheet::invert() {
  if (read_only_node_weights_ || stored_as_weights_) return false;
  end_text();
  end_slider();
  const Snapshot before = capture();
  const std::string tr = trim(text_);
  const std::string rewritten = rewrite_zero_weights_to_exclusions(tr);
  if (rewritten.empty()) {
    text_ = std::string(size_t(hand_cards_for_variant(variant_)), '*');
  } else {
    text_ = "!(" + rewritten + ")";
  }
  ++text_rev_;
  reevaluate();
  commit_change(before, "Invert Range");
  return true;
}

FieldCheck PloRangeSheet::replace_text(const std::string& text, const std::string& label) {
  end_text();
  end_slider();
  const std::string norm = normalize_suit_symbols(text);
  const gs::api::HandCount hc = gs::api::count_hands(variant_, norm, board_);
  if (!hc.status.ok()) {
    FieldCheck err;
    err.state = FieldState::kError;
    err.message = hc.status.message;
    return err;
  }
  const Snapshot before = capture();
  stored_as_weights_ = false;
  weights_b64_.clear();
  read_only_node_weights_ = false;
  text_ = norm;
  ++text_rev_;
  reevaluate();
  commit_change(before, label);
  return text_check_;
}

bool PloRangeSheet::swap_with_other() {
  if (other_label_.empty() || read_only_node_weights_ || stored_as_weights_) return false;
  end_text();
  end_slider();
  const Snapshot before = capture();
  std::swap(text_, other_text_);
  ++text_rev_;
  reevaluate();
  commit_change(before, "Swap Ranges");
  return true;
}

bool PloRangeSheet::undo() {
  end_text();
  end_slider();
  return undo_.undo();
}

bool PloRangeSheet::redo() {
  end_text();
  end_slider();
  return undo_.redo();
}

std::string PloRangeSheet::result() const {
  if (stored_as_weights_) {
    return Json{{"encoding", "iso_f32_b64"}, {"data", weights_b64_}}.dump();
  }
  return text_;
}

bool PloRangeSheet::changed() const {
  return text_ != opened_text_ || other_text_ != other_opened_ || stored_as_weights_ != opened_stored_as_weights_ ||
         weights_b64_ != opened_weights_b64_ || read_only_node_weights_ != opened_read_only_node_weights_;
}

}  // namespace gs::app
