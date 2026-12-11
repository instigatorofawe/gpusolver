#include "gpusolver/range.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>

namespace gs {

namespace {

constexpr std::string_view kRankChars = "23456789TJQKA";

enum class Kind : uint8_t { kPair, kSuited, kOffsuit, kBoth, kCombo };

// One parsed hand item: a hand class (pair / suited / offsuit / both) or a specific combo.
struct Item {
  Kind kind;
  int hi = 0, lo = 0;  // ranks, hi >= lo (classes only)
  Hole combo{};        // kCombo only
};

std::string_view trim(std::string_view s) {
  const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

[[noreturn]] void fail(std::string_view token, std::string_view why) {
  throw RangeParseError("invalid range token '" + std::string(token) + "': " + std::string(why));
}

int parse_rank(char c) {
  const auto r = kRankChars.find(char(std::toupper(static_cast<unsigned char>(c))));
  return r == std::string_view::npos ? -1 : int(r);
}

Item parse_item(std::string_view s, std::string_view token) {
  if (s.size() == 4) {
    const auto a = parse_card(s.substr(0, 2)), b = parse_card(s.substr(2, 2));
    if (!a || !b) fail(token, "expected a hand like 'AK', 'AKs', 'AKo', 'AA' or 'AhKh'");
    if (*a == *b) fail(token, "a combo needs two different cards");
    return Item{Kind::kCombo, 0, 0, canonical_hole(Hole{*a, *b})};
  }
  if (s.size() != 2 && s.size() != 3) fail(token, "expected a hand like 'AK', 'AKs', 'AKo', 'AA' or 'AhKh'");
  const int r1 = parse_rank(s[0]), r2 = parse_rank(s[1]);
  if (r1 < 0 || r2 < 0) fail(token, "unknown rank (expected one of 23456789TJQKA)");
  Item it{Kind::kBoth, std::max(r1, r2), std::min(r1, r2)};
  if (r1 == r2) it.kind = Kind::kPair;
  if (s.size() == 3) {
    const char q = char(std::tolower(static_cast<unsigned char>(s[2])));
    if (q != 's' && q != 'o') fail(token, "suffix must be 's' (suited) or 'o' (offsuit)");
    if (it.kind == Kind::kPair) fail(token, "a pair cannot be suited or offsuit");
    it.kind = q == 's' ? Kind::kSuited : Kind::kOffsuit;
  }
  return it;
}

// Sets every combo of a hand class to w.
void set_class(Range& r, Kind kind, int hi, int lo, float w) {
  for (int s1 = 0; s1 < 4; ++s1) {
    for (int s2 = 0; s2 < 4; ++s2) {
      if (kind == Kind::kPair) {
        if (s1 < s2) r.set_weight(combo_index(make_card(hi, s1), make_card(hi, s2)), w);
        continue;
      }
      const bool suited = s1 == s2;
      if ((kind == Kind::kSuited && !suited) || (kind == Kind::kOffsuit && suited)) continue;
      r.set_weight(combo_index(make_card(hi, s1), make_card(lo, s2)), w);
    }
  }
}

float parse_weight(std::string_view ws, std::string_view token) {
  ws = trim(ws);
  float w = 0.f;
  const auto res = std::from_chars(ws.data(), ws.data() + ws.size(), w);
  if (ws.empty() || res.ec != std::errc() || res.ptr != ws.data() + ws.size())
    fail(token, "weight is not a number");
  if (!std::isfinite(w) || w < 0.f || w > 1.f) fail(token, "weight must be in [0, 1]");
  return w;
}

void apply_token(Range& r, std::string_view token) {
  std::string_view body = token;
  float w = 1.f;
  if (const auto colon = token.find(':'); colon != std::string_view::npos) {
    body = trim(token.substr(0, colon));
    w = parse_weight(token.substr(colon + 1), token);
  }
  if (body.empty()) fail(token, "missing hand");

  if (body.back() == '+') {
    const Item it = parse_item(trim(body.substr(0, body.size() - 1)), token);
    if (it.kind == Kind::kCombo) fail(token, "'+' does not apply to a specific combo");
    if (it.kind == Kind::kPair) {
      for (int rk = it.hi; rk < 13; ++rk) set_class(r, Kind::kPair, rk, rk, w);
    } else {
      for (int k = it.lo; k < it.hi; ++k) set_class(r, it.kind, it.hi, k, w);
    }
    return;
  }

  if (const auto dash = body.find('-'); dash != std::string_view::npos) {
    const Item a = parse_item(trim(body.substr(0, dash)), token);
    const Item b = parse_item(trim(body.substr(dash + 1)), token);
    if (a.kind == Kind::kCombo || b.kind == Kind::kCombo) fail(token, "dash ranges need hand classes");
    if (a.kind != b.kind) fail(token, "both ends of a dash range must be the same kind of hand");
    if (a.kind == Kind::kPair) {
      for (int rk = std::min(a.hi, b.hi); rk <= std::max(a.hi, b.hi); ++rk)
        set_class(r, Kind::kPair, rk, rk, w);
    } else if (a.hi == b.hi) {
      for (int k = std::min(a.lo, b.lo); k <= std::max(a.lo, b.lo); ++k) set_class(r, a.kind, a.hi, k, w);
    } else if (a.hi - a.lo == b.hi - b.lo) {
      const int gap = a.hi - a.lo;
      for (int h = std::min(a.hi, b.hi); h <= std::max(a.hi, b.hi); ++h) set_class(r, a.kind, h, h - gap, w);
    } else {
      fail(token, "dash range ends must share the top card or the gap between ranks");
    }
    return;
  }

  const Item it = parse_item(body, token);
  if (it.kind == Kind::kCombo)
    r.set_weight(it.combo, w);
  else
    set_class(r, it.kind, it.hi, it.lo, w);
}

// ---------------------------------------------------------------------------
// Formatting
// ---------------------------------------------------------------------------

std::string weight_suffix(float w) {
  if (w == 1.f) return {};
  char buf[32];
  const auto res = std::to_chars(buf, buf + sizeof(buf), w);
  return ":" + std::string(buf, res.ptr);
}

// The combos of one hand class, in combo-index order.
struct ClassCombos {
  std::array<int, 12> idx{};
  int n = 0;
};
ClassCombos class_combos(Kind kind, int hi, int lo) {
  ClassCombos c;
  for (int s1 = 0; s1 < 4; ++s1)
    for (int s2 = 0; s2 < 4; ++s2) {
      if (kind == Kind::kPair) {
        if (s1 < s2) c.idx[c.n++] = combo_index(make_card(hi, s1), make_card(hi, s2));
      } else if ((s1 == s2) == (kind == Kind::kSuited)) {
        c.idx[c.n++] = combo_index(make_card(hi, s1), make_card(lo, s2));
      }
    }
  std::sort(c.idx.begin(), c.idx.begin() + c.n);
  return c;
}

// Most frequent weight among a class's combos (ties: the one met first in combo order).
float modal_weight(const std::array<float, kNumCombos>& w, const ClassCombos& c) {
  float best = 0.f;
  int best_n = 0;
  for (int i = 0; i < c.n; ++i) {
    int n = 0;
    for (int j = 0; j < c.n; ++j) n += w[c.idx[j]] == w[c.idx[i]];
    if (n > best_n) best_n = n, best = w[c.idx[i]];
  }
  return best;
}

std::string class_name(Kind kind, int hi, int lo) {
  std::string s{kRankChars[hi], kRankChars[lo]};
  if (kind == Kind::kSuited) s += 's';
  if (kind == Kind::kOffsuit) s += 'o';
  return s;
}

}  // namespace

Range Range::parse(std::string_view text) {
  Range r;
  if (trim(text).empty()) return r;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t comma = std::min(text.find(',', pos), text.size());
    const std::string_view token = trim(text.substr(pos, comma - pos));
    if (token.empty()) throw RangeParseError("invalid range: empty token at offset " + std::to_string(pos));
    apply_token(r, token);
    pos = comma + 1;
  }
  return r;
}

Range Range::full() {
  Range r;
  r.weights_.fill(1.f);
  return r;
}

int Range::num_combos() const {
  return int(std::count_if(weights_.begin(), weights_.end(), [](float w) { return w > 0.f; }));
}

std::string Range::to_string() const {
  std::vector<std::string> tokens;
  std::array<float, kNumCombos> covered;
  covered.fill(0.f);
  const auto cover = [&](Kind kind, int hi, int lo, float w) {
    const ClassCombos c = class_combos(kind, hi, lo);
    for (int i = 0; i < c.n; ++i) covered[c.idx[i]] = w;
  };

  // Pairs, AA down to 22, merged into runs of equal weight.
  std::array<float, 13> wp;
  for (int r = 0; r < 13; ++r) wp[r] = modal_weight(weights_, class_combos(Kind::kPair, r, r));
  for (int top = 12; top >= 0;) {
    int bot = top;
    while (bot > 0 && wp[bot - 1] == wp[top]) --bot;
    if (wp[top] != 0.f) {
      std::string t = class_name(Kind::kPair, top, top);
      if (top == 12 && bot < 12)
        t = class_name(Kind::kPair, bot, bot) + "+";
      else if (bot < top)
        t += "-" + class_name(Kind::kPair, bot, bot);
      tokens.push_back(t + weight_suffix(wp[top]));
      for (int r = bot; r <= top; ++r) cover(Kind::kPair, r, r, wp[top]);
    }
    top = bot - 1;
  }

  // Non-pairs: per top card, runs of kickers with the same kind and weight.
  for (int hi = 12; hi >= 1; --hi) {
    std::array<float, 13> ws{}, wo{};
    for (int k = 0; k < hi; ++k) {
      ws[k] = modal_weight(weights_, class_combos(Kind::kSuited, hi, k));
      wo[k] = modal_weight(weights_, class_combos(Kind::kOffsuit, hi, k));
    }
    for (Kind kind : {Kind::kBoth, Kind::kSuited, Kind::kOffsuit}) {
      // Weight this kind contributes at kicker k (0 = not emitted by this kind).
      const auto kw = [&](int k) -> float {
        if (kind == Kind::kBoth) return ws[k] == wo[k] ? ws[k] : 0.f;
        if (ws[k] == wo[k]) return 0.f;
        return kind == Kind::kSuited ? ws[k] : wo[k];
      };
      for (int ktop = hi - 1; ktop >= 0;) {
        const float w = kw(ktop);
        int kbot = ktop;
        while (kbot > 0 && kw(kbot - 1) == w) --kbot;
        if (w != 0.f) {
          std::string t;
          if (ktop == hi - 1 && kbot < ktop)
            t = class_name(kind, hi, kbot) + "+";
          else if (kbot < ktop)
            t = class_name(kind, hi, ktop) + "-" + class_name(kind, hi, kbot);
          else
            t = class_name(kind, hi, ktop);
          tokens.push_back(t + weight_suffix(w));
          for (int k = kbot; k <= ktop; ++k) {
            if (kind == Kind::kBoth) {
              cover(Kind::kSuited, hi, k, w);
              cover(Kind::kOffsuit, hi, k, w);
            } else {
              cover(kind, hi, k, w);
            }
          }
        }
        ktop = kbot - 1;
      }
    }
  }

  // Specific combos whose weight differs from their class token (including ":0" removals).
  for (int i = 0; i < kNumCombos; ++i)
    if (weights_[i] != covered[i]) tokens.push_back(hole_string(combo_hole(i)) + weight_suffix(weights_[i]));

  std::string out;
  for (const auto& t : tokens) {
    if (!out.empty()) out += ',';
    out += t;
  }
  return out;
}

PrivateHands private_hands(const Range& range, CardMask board) {
  PrivateHands ph;
  for (int i = 0; i < kNumCombos; ++i) {
    const float w = range.weight(i);
    if (w > 0.f && !overlaps(combo_mask(i), board)) {
      ph.hands.push_back(combo_hole(i));
      ph.weights.push_back(w);
    }
  }
  return ph;
}

HandIndexMap hand_index_map(const std::vector<Hole>& hands) {
  HandIndexMap m;
  m.fill(-1);
  for (size_t i = 0; i < hands.size(); ++i) m[combo_index(hands[i])] = int16_t(i);
  return m;
}

Dealable ranges_dealable(std::span<const std::array<float, kNumCombos>> weights, uint64_t budget) {
  std::vector<std::vector<uint16_t>> support;
  for (const auto& w : weights) {
    std::vector<uint16_t> s;
    for (int c = 0; c < kNumCombos; ++c)
      if (w[size_t(c)] > 0.f) s.push_back(uint16_t(c));
    if (s.empty()) return Dealable::kNo;
    support.push_back(std::move(s));
  }
  // Smallest first; equal ranges next to each other, which take their combos in ascending order (any deal
  // permutes into that order, so the search skips the permutations).
  std::sort(support.begin(), support.end(),
            [](const auto& a, const auto& b) { return a.size() != b.size() ? a.size() < b.size() : a < b; });
  uint64_t steps = 0;
  bool out_of_budget = false;
  // Depth-first: seat i takes a combo disjoint from `used`; true when every seat from i on has one.
  auto search = [&](auto& self, size_t i, CardMask used, size_t prev_pos) -> bool {
    if (i == support.size()) return true;
    const bool same = i > 0 && support[i] == support[i - 1];
    for (size_t k = same ? prev_pos + 1 : 0; k < support[i].size(); ++k) {
      if (++steps > budget) {
        out_of_budget = true;
        return false;
      }
      const CardMask m = combo_mask(support[i][k]);
      if (overlaps(m, used)) continue;
      if (self(self, i + 1, used | m, k)) return true;
      if (out_of_budget) return false;
    }
    return false;
  };
  if (search(search, 0, CardMask(0), 0)) return Dealable::kYes;
  return out_of_budget ? Dealable::kUnknown : Dealable::kNo;
}

Dealable hands_dealable(std::span<const std::vector<CardMask>> support_in, uint64_t budget) {
  std::vector<std::vector<CardMask>> support(support_in.begin(), support_in.end());
  // Counting bound first (exact for K-card conflicts the search would take too long to exhaust, "AA**" for three
  // seats): for a group of cards (one card, a rank's four, a suit's thirteen), every hand of a seat holds at least
  // that seat's minimum of the group; if the minima over the seats exceed the group's size, no deal exists.
  std::array<int, 13> rank_need{};
  std::array<int, 4> suit_need{};
  CardMask required_all = 0;
  for (auto& s : support) {
    if (s.empty()) return Dealable::kNo;
    std::sort(s.begin(), s.end());
    CardMask required = ~CardMask(0);
    std::array<int, 13> rmin;
    std::array<int, 4> smin;
    rmin.fill(4);
    smin.fill(13);
    for (CardMask m : s) {
      required &= m;
      for (int r = 0; r < 13; ++r) rmin[size_t(r)] = std::min(rmin[size_t(r)], std::popcount((m >> (4 * r)) & 0xFu));
      constexpr CardMask kClubs = 0x1111111111111ull;  // one bit per rank, suit 0
      for (int u = 0; u < 4; ++u) smin[size_t(u)] = std::min(smin[size_t(u)], std::popcount(m & (kClubs << u)));
    }
    if (required & required_all) return Dealable::kNo;
    required_all |= required;
    for (int r = 0; r < 13; ++r)
      if ((rank_need[size_t(r)] += rmin[size_t(r)]) > 4) return Dealable::kNo;
    for (int u = 0; u < 4; ++u)
      if ((suit_need[size_t(u)] += smin[size_t(u)]) > 13) return Dealable::kNo;
  }
  // As ranges_dealable: smallest first, equal supports adjacent and taken in ascending order.
  std::sort(support.begin(), support.end(),
            [](const auto& a, const auto& b) { return a.size() != b.size() ? a.size() < b.size() : a < b; });
  uint64_t steps = 0;
  bool out_of_budget = false;
  auto search = [&](auto& self, size_t i, CardMask used, size_t prev_pos) -> bool {
    if (i == support.size()) return true;
    const bool same = i > 0 && support[i] == support[i - 1];
    for (size_t k = same ? prev_pos + 1 : 0; k < support[i].size(); ++k) {
      if (++steps > budget) {
        out_of_budget = true;
        return false;
      }
      const CardMask m = support[i][k];
      if (overlaps(m, used)) continue;
      if (self(self, i + 1, used | m, k)) return true;
      if (out_of_budget) return false;
    }
    return false;
  };
  if (search(search, 0, CardMask(0), 0)) return Dealable::kYes;
  return out_of_budget ? Dealable::kUnknown : Dealable::kNo;
}

}  // namespace gs
