// PLO range expressions (plo_range.hpp; contract docs/design/plo.md §4, notes docs/design/pl2.md §2).
//
// A recursive-descent parser builds a node list in post-order (children before parents), so evaluating one hand
// is a single forward pass over the nodes. Macros are parsed from their published expansions ($ds = xxyy, ...)
// into the same node list, with the macro token's position on every node they add.
#include "gpusolver/plo_range.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <string>
#include <utility>

#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"

namespace gs {

namespace {

constexpr std::string_view kRankChars = "23456789TJQKA";
constexpr std::string_view kSuitChars = "cdhs";
constexpr std::string_view kRankVars = "RONP";
constexpr std::string_view kSuitVars = "wxyz";

int rank_index(char c) {
  const size_t i = kRankChars.find(c);
  return c != '\0' && i != std::string_view::npos ? int(i) : -1;
}
int index_in(std::string_view set, char c) {
  const size_t i = set.find(c);
  return c != '\0' && i != std::string_view::npos ? int(i) : -1;
}

// Shortest plain decimal that reads back as the same double ("50", "12.5", "0.0001"): fixed notation, never an
// exponent, because the grammar's numbers are digits and one '.' (normalized() must parse back). Values here are
// 0..100, so the longest output (the smallest subnormal) is about 330 characters.
std::string fmt_number(double v) {
  char buf[512];
  const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
  if (res.ec != std::errc()) throw std::logic_error("plo range: number does not fit the format buffer");
  return std::string(buf, res.ptr);
}

enum class Kind : uint8_t { kPattern, kRundown, kSuits, kPercent, kUnion, kInter, kExcept, kNot, kWeight, kMacro };

// One card spec of a pattern.
struct Spec {
  enum RankKind : uint8_t { kAnyRank, kRanks, kRankVar };
  enum SuitKind : uint8_t { kAnySuit, kSuit, kSuitVar };
  uint8_t rkind = kAnyRank;
  uint16_t ranks = 0;    // kRanks: allowed ranks (bit r)
  uint8_t rvar = 0;      // kRankVar: 0..3 = R O N P
  bool bracket = false;  // kRanks written as a set ([..]), not a single rank
  bool star = false;     // written '*'
  uint8_t skind = kAnySuit;
  uint8_t suit = 0;  // kSuit
  uint8_t svar = 0;  // kSuitVar: 0..3 = w x y z

  bool single_rank() const { return rkind == kRanks && !bracket; }
  bool constrains() const { return rkind != kAnyRank || skind != kAnySuit; }
};

struct Pattern {
  std::vector<Spec> specs;
  uint16_t explicit_ranks = 0;  // ranks named by single-rank specs (rank variables avoid them)
  uint8_t explicit_suits = 0;   // suits named explicitly (suit variables avoid them)
  std::vector<uint8_t> order;   // constraining specs, most selective first (pure wildcards are always placeable)
};

struct Node {
  Kind kind = Kind::kPattern;
  uint32_t off = 0, len = 0;  // source span
  int a = -1, b = -1;         // operands (binary, unary, weight, macro expansion)
  std::vector<int> kids;      // union
  int pattern = -1;           // kPattern
  int gaps = 0;               // kRundown
  SuitClass suits{};          // kSuits: the hand's suit class (hand_shape) must be this one
  float weight = 1;           // kWeight: w / 100
  double pct = 100;           // kWeight: as written
  double lo = 0, hi = 0;      // kPercent
  const PloRanking* ranking = nullptr;
  int band = -1;     // kPercent: index into Impl::bands
  std::string name;  // kMacro: lower-case name without '$'
  bool warn = false; // a union term or a pattern: warn when it matches no hand
};

// Pattern matching: can the constraining specs take distinct cards of the hand, each matching, with consistent
// variable bindings? Backtracking over at most K! assignments, pruned by the most selective specs first.
struct Matcher {
  const Pattern& p;
  int k;
  std::array<int8_t, kMaxHandCards> rk{}, su{};
  std::array<int8_t, 4> rbind{-1, -1, -1, -1}, sbind{-1, -1, -1, -1};

  bool assign(size_t i, unsigned used) {
    if (i == p.order.size()) return true;
    const Spec& s = p.specs[p.order[i]];
    for (int j = 0; j < k; ++j) {
      if ((used >> j) & 1) continue;
      const int r = rk[size_t(j)], st = su[size_t(j)];
      int bind_r = -1, bind_s = -1;
      if (s.rkind == Spec::kRanks) {
        if (!((s.ranks >> r) & 1)) continue;
      } else if (s.rkind == Spec::kRankVar) {
        if (rbind[s.rvar] >= 0) {
          if (rbind[s.rvar] != r) continue;
        } else {
          if ((p.explicit_ranks >> r) & 1) continue;
          if (std::find(rbind.begin(), rbind.end(), r) != rbind.end()) continue;
          bind_r = s.rvar;
        }
      }
      if (s.skind == Spec::kSuit) {
        if (st != s.suit) continue;
      } else if (s.skind == Spec::kSuitVar) {
        if (sbind[s.svar] >= 0) {
          if (sbind[s.svar] != st) continue;
        } else {
          if ((p.explicit_suits >> st) & 1) continue;
          if (std::find(sbind.begin(), sbind.end(), st) != sbind.end()) continue;
          bind_s = s.svar;
        }
      }
      if (bind_r >= 0) rbind[size_t(bind_r)] = int8_t(r);
      if (bind_s >= 0) sbind[size_t(bind_s)] = int8_t(st);
      if (assign(i + 1, used | (1u << j))) return true;
      if (bind_r >= 0) rbind[size_t(bind_r)] = -1;
      if (bind_s >= 0) sbind[size_t(bind_s)] = -1;
    }
    return false;
  }
};

bool match_pattern(const Pattern& p, const HoleCards& h) {
  Matcher m{p, h.k};
  for (int j = 0; j < h.k; ++j) {
    m.rk[size_t(j)] = int8_t(rank_of(h.c[size_t(j)]));
    m.su[size_t(j)] = int8_t(suit_of(h.c[size_t(j)]));
  }
  return m.assign(0, 0);
}

bool is_rundown(const HoleCards& h, int gaps) {
  unsigned ranks = 0;
  for (int j = 0; j < h.k; ++j) ranks |= 1u << rank_of(h.c[size_t(j)]);
  if (std::popcount(ranks) != h.k) return false;
  const int span = (31 - std::countl_zero(ranks)) - std::countr_zero(ranks);
  return span == h.k - 1 + gaps;
}

std::string spec_text(const Spec& s) {
  std::string out;
  if (s.star) {
    out += '*';
  } else if (s.rkind == Spec::kRankVar) {
    out += kRankVars[s.rvar];
  } else if (s.rkind == Spec::kRanks && !s.bracket) {
    out += kRankChars[size_t(std::countr_zero(s.ranks))];
  } else if (s.rkind == Spec::kRanks) {
    // Descending; runs of three or more as X-Y, the rest listed: [A-T,5,3].
    out += '[';
    bool first = true;
    for (int r = 12; r >= 0;) {
      if (!((s.ranks >> r) & 1)) {
        --r;
        continue;
      }
      int lo = r;
      while (lo > 0 && ((s.ranks >> (lo - 1)) & 1)) --lo;
      const auto item = [&](int x) {
        if (!first) out += ',';
        first = false;
        out += kRankChars[size_t(x)];
      };
      if (r - lo >= 2) {
        item(r);
        out += '-';
        out += kRankChars[size_t(lo)];
      } else {
        for (int x = r; x >= lo; --x) item(x);
      }
      r = lo - 1;
    }
    out += ']';
  }
  if (s.skind == Spec::kSuit) out += kSuitChars[s.suit];
  if (s.skind == Spec::kSuitVar) out += kSuitVars[s.svar];
  return out;
}

}  // namespace

std::string plo_hand_kind_name(int cards) {
  if (cards == 2) return "hold'em";
  return "PLO" + std::to_string(cards);
}

struct PloRangeExpr::Impl {
  int k = 4;
  std::string text;
  std::vector<Node> nodes;
  std::vector<Pattern> patterns;
  std::vector<std::vector<uint8_t>> bands;  // top-% membership per preflop class
  int root = -1;
  bool needs_class = false;
  std::vector<PloRangeDiagnostic> warnings;

  void eval(const HoleCards& h, uint32_t cls, float* v) const {
    for (size_t i = 0; i < nodes.size(); ++i) {
      const Node& n = nodes[i];
      float r = -1;
      switch (n.kind) {
        case Kind::kPattern:
          r = match_pattern(patterns[size_t(n.pattern)], h) ? 1.f : -1.f;
          break;
        case Kind::kRundown:
          r = is_rundown(h, n.gaps) ? 1.f : -1.f;
          break;
        case Kind::kSuits:
          r = hand_shape(h).suits == n.suits ? 1.f : -1.f;
          break;
        case Kind::kPercent:
          r = bands[size_t(n.band)][cls] ? 1.f : -1.f;
          break;
        case Kind::kUnion:
          for (int c : n.kids)
            if (v[c] >= 0) r = v[c];
          break;
        case Kind::kInter:
          r = v[n.a] >= 0 && v[n.b] >= 0 ? v[n.a] * v[n.b] : -1.f;
          break;
        case Kind::kExcept:
          r = v[n.a] >= 0 && v[n.b] < 0 ? v[n.a] : -1.f;
          break;
        case Kind::kNot:
          r = v[n.a] < 0 ? 1.f : -1.f;
          break;
        case Kind::kWeight:
          r = v[n.a] >= 0 ? n.weight : -1.f;
          break;
        case Kind::kMacro:
          r = v[n.a];
          break;
      }
      v[i] = r;
    }
  }

  // Precedence levels for printing: union 0, intersection / exclusion 1, weight 2, atoms 3.
  int level(int i) const {
    switch (nodes[size_t(i)].kind) {
      case Kind::kUnion:
        return 0;
      case Kind::kInter:
      case Kind::kExcept:
        return 1;
      case Kind::kWeight:
        return 2;
      default:
        return 3;
    }
  }

  void print(int i, int need, std::string& out) const {
    const bool paren = level(i) < need;
    if (paren) out += '(';
    const Node& n = nodes[size_t(i)];
    switch (n.kind) {
      case Kind::kPattern: {
        const Pattern& p = patterns[size_t(n.pattern)];
        for (const Spec& s : p.specs) out += spec_text(s);
        for (size_t j = p.specs.size(); j < size_t(k); ++j) out += '*';
        break;
      }
      case Kind::kRundown:
      case Kind::kSuits:
      case Kind::kMacro:
        out += '$';
        out += n.name;
        break;
      case Kind::kPercent:
        if (n.lo > 0) out += fmt_number(n.lo) + "%-";
        out += fmt_number(n.hi) + "%";
        out += n.ranking->name;
        break;
      case Kind::kUnion:
        for (size_t j = 0; j < n.kids.size(); ++j) {
          if (j) out += ',';
          print(n.kids[j], 1, out);
        }
        break;
      case Kind::kInter:
      case Kind::kExcept:
        print(n.a, 1, out);
        out += n.kind == Kind::kInter ? ':' : '!';
        print(n.b, 2, out);
        break;
      case Kind::kNot:
        out += '!';
        print(n.a, 3, out);
        break;
      case Kind::kWeight:
        print(n.a, 3, out);
        out += '@' + fmt_number(n.pct);
        break;
    }
    if (paren) out += ')';
  }
};

namespace {

using Impl = PloRangeExpr::Impl;

struct Parser {
  std::string_view t;
  size_t p = 0;
  Impl& im;
  int k;

  [[noreturn]] void fail(size_t off, size_t len, const std::string& msg) const {
    throw PloRangeError(uint32_t(off), uint32_t(len), msg);
  }
  void ws() {
    while (p < t.size() && std::isspace(static_cast<unsigned char>(t[p]))) ++p;
  }
  char peek() const { return p < t.size() ? t[p] : '\0'; }
  std::string shown(size_t off) const {
    if (off >= t.size()) return "the end";
    const unsigned char c = static_cast<unsigned char>(t[off]);
    if (c < 0x20 || c >= 0x7f) {
      char buf[16];
      std::snprintf(buf, sizeof(buf), "byte 0x%02X", unsigned(c));
      return buf;
    }
    return std::string("'") + char(c) + "'";
  }

  int push(Node n) {
    im.nodes.push_back(std::move(n));
    return int(im.nodes.size()) - 1;
  }
  uint32_t end_of(int i) const { return im.nodes[size_t(i)].off + im.nodes[size_t(i)].len; }

  int parse_union() {
    const int first = parse_inter();
    ws();
    if (peek() != ',') return first;
    Node u;
    u.kind = Kind::kUnion;
    u.kids.push_back(first);
    while (peek() == ',') {
      ++p;
      ws();
      u.kids.push_back(parse_inter());
      ws();
    }
    u.off = im.nodes[size_t(first)].off;
    u.len = end_of(u.kids.back()) - u.off;
    // Each term warns when it matches nothing, except a weighted term whose operand already warns (a pattern:
    // "AxAx@50,KK" gives one warning, for AxAx, not a second for AxAx@50).
    for (int c : u.kids) {
      Node& n = im.nodes[size_t(c)];
      if (n.kind == Kind::kWeight && im.nodes[size_t(n.a)].warn) continue;
      n.warn = true;
    }
    return push(std::move(u));
  }

  int parse_inter() {
    int left = parse_postfix();
    for (;;) {
      ws();
      const char c = peek();
      if (c != ':' && c != '!') return left;
      ++p;
      ws();
      const int right = parse_postfix();
      Node n;
      n.kind = c == ':' ? Kind::kInter : Kind::kExcept;
      n.a = left;
      n.b = right;
      n.off = im.nodes[size_t(left)].off;
      n.len = end_of(right) - n.off;
      left = push(std::move(n));
    }
  }

  // A decimal number (digits with at most one '.'); nullopt-like: returns false if none at p.
  bool number(double& v, size_t& len) const {
    size_t q = p;
    bool dot = false, digit = false;
    while (q < t.size() && (std::isdigit(static_cast<unsigned char>(t[q])) || (t[q] == '.' && !dot))) {
      dot = dot || t[q] == '.';
      digit = digit || t[q] != '.';
      ++q;
    }
    if (!digit) return false;
    const auto res = std::from_chars(t.data() + p, t.data() + q, v);
    if (res.ec != std::errc() || res.ptr != t.data() + q) return false;
    len = q - p;
    return true;
  }

  int parse_postfix() {
    const int prim = parse_primary();
    ws();
    if (peek() != '@') return prim;
    const size_t at = p++;
    double w = 0;
    size_t len = 0;
    if (!number(w, len)) fail(at, 1, "expected a weight (a percentage, 0 to 100) after @");
    const std::string num(t.substr(p, len));
    p += len;
    if (peek() == '%') ++p;
    if (w > 100) fail(at, p - at, "weight " + num + " is outside 0 to 100");
    if (w > 0 && w < 1)
      im.warnings.push_back({PloRangeDiagnostic::kWarning, uint32_t(at), uint32_t(p - at),
                             "@" + num + " is a weight of " + num + "%; weights are percentages (@50 is half)"});
    Node n;
    n.kind = Kind::kWeight;
    n.a = prim;
    n.pct = w;
    n.weight = float(w / 100.0);
    n.off = im.nodes[size_t(prim)].off;
    n.len = uint32_t(p) - n.off;
    return push(std::move(n));
  }

  int parse_primary() {
    ws();
    if (p >= t.size()) fail(p, 0, "expected a hand pattern at the end");
    int node;
    const size_t off = p;
    if (t[p] == '!') {
      ++p;
      ws();
      const int child = parse_primary();
      Node n;
      n.kind = Kind::kNot;
      n.a = child;
      n.off = uint32_t(off);
      n.len = end_of(child) - n.off;
      return push(std::move(n));
    }
    if (t[p] == '(') {
      ++p;
      ws();
      if (peek() == ')') fail(off, p + 1 - off, "empty parentheses");
      node = parse_union();
      ws();
      if (peek() != ')') fail(off, 1, "missing ) for this (");
      ++p;
      im.nodes[size_t(node)].off = uint32_t(off);  // the group's span includes its parentheses
      im.nodes[size_t(node)].len = uint32_t(p - off);
    } else {
      node = parse_base();
    }
    // A macro glued to a term intersects it (AA$ds = AA:$ds, 15%$np).
    while (peek() == '$') {
      const int m = parse_macro();
      Node n;
      n.kind = Kind::kInter;
      n.a = node;
      n.b = m;
      n.off = im.nodes[size_t(node)].off;
      n.len = end_of(m) - n.off;
      node = push(std::move(n));
    }
    return node;
  }

  int parse_base() {
    const char c = peek();
    if (c == '$') return parse_macro();
    if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
      double v = 0;
      size_t len = 0;
      if (number(v, len) && p + len < t.size() && t[p + len] == '%') return parse_percent();
    }
    return parse_pattern();
  }

  int parse_percent() {
    const size_t off = p;
    double a = 0, b = 0;
    size_t len = 0;
    number(a, len);
    std::string a_text(t.substr(p, len));
    p += len + 1;  // the number and '%'
    bool band = false;
    std::string b_text;
    if (peek() == '-') {
      const size_t save = p++;
      if (number(b, len) && p + len < t.size() && t[p + len] == '%') {
        b_text = std::string(t.substr(p, len));
        p += len + 1;
        band = true;
      } else {
        p = save;
      }
    }
    // A ranking name glued on (15%plo4_eq_v1), as the published family's 15%6h.
    const size_t name_off = p;
    while (p < t.size() && (std::islower(static_cast<unsigned char>(t[p])) ||
                            std::isdigit(static_cast<unsigned char>(t[p])) || t[p] == '_'))
      ++p;
    const std::string name(t.substr(name_off, p - name_off));
    const double lo = band ? a : 0, hi = band ? b : a;
    if (hi > 100) fail(off, p - off, (band ? b_text : a_text) + "% is above 100%");
    if (lo > hi) fail(off, p - off, a_text + "%-" + b_text + "%: the first percentage must not exceed the second");
    const PloRanking* r = nullptr;
    if (name.empty()) {
      r = default_plo_ranking(k);
      if (!r)
        fail(off, p - off,
             k == 4 ? "this build has no ranking plo4_eq_v1 for top-% ranges"
                    : "there is no ranking of " + plo_hand_kind_name(k) + " hands for top-% ranges");
    } else {
      r = find_plo_ranking(name);
      if (!r) fail(name_off, name.size(), "unknown ranking " + name);
      if (r->cards != k)
        fail(name_off, name.size(),
             "ranking " + name + " ranks " + plo_hand_kind_name(r->cards) + " hands, not " + plo_hand_kind_name(k));
    }
    Node n;
    n.kind = Kind::kPercent;
    n.lo = lo;
    n.hi = hi;
    n.ranking = r;
    n.band = int(im.bands.size());
    im.bands.push_back(plo_ranking_band(*r, lo, hi));
    im.needs_class = true;
    n.off = uint32_t(off);
    n.len = uint32_t(p - off);
    return push(std::move(n));
  }

  int parse_macro() {
    const size_t off = p++;
    const size_t name_off = p;
    while (p < t.size() && (std::isalnum(static_cast<unsigned char>(t[p])) || t[p] == '_')) ++p;
    std::string name(t.substr(name_off, p - name_off));
    if (name.empty()) fail(off, 1, "expected a macro name after $");
    for (char& ch : name) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    const uint32_t len = uint32_t(p - off);
    if (name == "0g" || name == "1g" || name == "2g") {
      Node n;
      n.kind = Kind::kRundown;
      n.gaps = name[0] - '0';
      n.name = name;
      n.off = uint32_t(off);
      n.len = len;
      return push(std::move(n));
    }
    // Suit macros are the hand's suit class (hand_shape, plo_taxonomy.hpp), so each hand has exactly one and the
    // macros agree with the `suits` group key for every K: $r no two cards of a suit, $ss exactly one suit with
    // two cards and the rest single, $ds exactly two suits with two cards and the rest single. PLO4: wxyz, xxyz,
    // xxyy; PLO5: -, xxyzw, xxyyz; PLO6: -, -, xxyyzw. Not for hold'em ($s / $o there) or a K the class cannot
    // occur in (rainbow PLO5).
    if (name == "ds" || name == "ss" || name == "r") {
      const SuitClass sc = name == "ds" ? SuitClass::kDoubleSuited
                           : name == "ss" ? SuitClass::kSingleSuited
                                          : SuitClass::kRainbow;
      const int max_k = name == "ds" ? 6 : name == "ss" ? 5 : 4;
      const int min_k = name == "ds" ? 4 : 3;
      if (k < min_k || k > max_k)
        fail(off, len, "$" + name + " is not defined for " + plo_hand_kind_name(k) + " hands");
      Node n;
      n.kind = Kind::kSuits;
      n.suits = sc;
      n.name = name;
      n.off = uint32_t(off);
      n.len = len;
      return push(std::move(n));
    }
    std::string_view exp;
    if (name == "np") exp = "!RR";
    else if (name == "1p") exp = "RR!RRR!RROO";
    else if (name == "2p") exp = "RROO!RRR";
    else if (name == "s" || name == "o")
      fail(off, len, "unknown macro $" + name + " ($s and $o are hold'em macros; write xx or xy)");
    else
      fail(off, len, "unknown macro $" + name);
    const size_t first_new = im.nodes.size();
    Parser sub{exp, 0, im, k};
    int child;
    try {
      child = sub.parse_union();
    } catch (const PloRangeError&) {
      fail(off, len, "$" + name + " is not defined for " + plo_hand_kind_name(k) + " hands");
    }
    for (size_t i = first_new; i < im.nodes.size(); ++i) {
      im.nodes[i].off = uint32_t(off);  // diagnostics point at the macro, not into its expansion
      im.nodes[i].len = len;
      im.nodes[i].warn = false;
    }
    Node n;
    n.kind = Kind::kMacro;
    n.a = child;
    n.name = name;
    n.off = uint32_t(off);
    n.len = len;
    return push(std::move(n));
  }

  // [A-T,5] / [AKQ]: returns the rank mask; p is past the ']'.
  uint16_t parse_set() {
    const size_t open = p++;
    uint16_t mask = 0;
    for (;;) {
      if (p >= t.size()) fail(open, 1, "missing ] for this [");
      const char c = t[p];
      if (c == ']') break;
      if (c == ',' || c == ' ') {
        ++p;
        continue;
      }
      const int r1 = rank_index(c);
      if (r1 < 0) {
        if (rank_index(char(std::toupper(static_cast<unsigned char>(c)))) >= 0)
          fail(p, 1, std::string("ranks are upper case: write ") + char(std::toupper(static_cast<unsigned char>(c))));
        fail(p, 1, "expected a rank in the rank set, found " + shown(p));
      }
      ++p;
      int r2 = r1;
      if (peek() == '-') {
        ++p;
        r2 = rank_index(peek());
        if (r2 < 0) fail(p, 1, "expected a rank after - in the rank set, found " + shown(p));
        ++p;
      }
      for (int r = std::min(r1, r2); r <= std::max(r1, r2); ++r) mask = uint16_t(mask | (1u << r));
    }
    ++p;
    if (!mask) fail(open, p - open, "empty rank set");
    return mask;
  }

  static bool ends_pattern(char c) {
    return c == '\0' || c == ',' || c == ':' || c == '!' || c == '@' || c == '(' || c == ')' || c == '$' ||
           std::isspace(static_cast<unsigned char>(c));
  }

  int parse_pattern() {
    const size_t off = p;
    Pattern pat;
    while (!ends_pattern(peek())) {
      const char c = t[p];
      Spec s;
      bool part = false;
      if (const int r = rank_index(c); r >= 0) {
        s.rkind = Spec::kRanks;
        s.ranks = uint16_t(1u << r);
        ++p;
        part = true;
      } else if (const int v = index_in(kRankVars, c); v >= 0) {
        s.rkind = Spec::kRankVar;
        s.rvar = uint8_t(v);
        ++p;
        part = true;
      } else if (c == '[') {
        s.rkind = Spec::kRanks;
        s.ranks = parse_set();
        s.bracket = true;
        part = true;
      } else if (c == '*') {
        s.star = true;
        ++p;
        part = true;
      }
      if (const int su = index_in(kSuitChars, peek()); su >= 0) {
        s.skind = Spec::kSuit;
        s.suit = uint8_t(su);
        ++p;
        part = true;
      } else if (const int sv = index_in(kSuitVars, peek()); sv >= 0) {
        s.skind = Spec::kSuitVar;
        s.svar = uint8_t(sv);
        ++p;
        part = true;
      }
      if (!part) {
        const bool two_ranks = pat.specs.size() == 2 && p - off == 2 && pat.specs[0].single_rank() &&
                               pat.specs[1].single_rank() && pat.specs[0].skind == Spec::kAnySuit &&
                               pat.specs[1].skind == Spec::kAnySuit && pat.specs[0].ranks != pat.specs[1].ranks;
        if (c == 'o' && two_ranks && ends_pattern(p + 1 < t.size() ? t[p + 1] : '\0')) holdem_error(off);
        if (c == '+')
          fail(p, 1, "+ (or better) is not supported in " + plo_hand_kind_name(k) + " ranges; list the hands");
        if (c == '-') fail(p, 1, "rank ranges go in brackets: [A-T]");
        if (rank_index(char(std::toupper(static_cast<unsigned char>(c)))) >= 0)
          fail(p, 1, std::string("ranks are upper case: write ") + char(std::toupper(static_cast<unsigned char>(c))));
        if (pat.specs.empty()) fail(p, 1, "expected a hand pattern, found " + shown(p));
        fail(p, 1, "unexpected " + shown(p) + " in a hand pattern");
      }
      pat.specs.push_back(s);
    }
    const size_t len = p - off;
    if (pat.specs.empty()) {
      if (p >= t.size()) fail(p, 0, "expected a hand pattern at the end");
      fail(p, 1, "expected a hand pattern, found " + shown(p));
    }
    // AKs: a hold'em suited token, which would otherwise read as an ace and the king of spades (plo.md §4.4).
    if (pat.specs.size() == 2 && len == 3 && pat.specs[0].single_rank() && pat.specs[0].skind == Spec::kAnySuit &&
        pat.specs[1].single_rank() && pat.specs[1].skind == Spec::kSuit && pat.specs[1].suit == 3 &&
        pat.specs[0].ranks != pat.specs[1].ranks)
      holdem_error(off);
    const std::string text(t.substr(off, len));
    if (pat.specs.size() > size_t(k))
      fail(off, len,
           text + " has " + std::to_string(pat.specs.size()) + " cards; " + plo_hand_kind_name(k) + " hands have " +
               std::to_string(k));
    uint64_t seen = 0;
    for (const Spec& s : pat.specs) {
      if (s.single_rank()) pat.explicit_ranks = uint16_t(pat.explicit_ranks | s.ranks);
      if (s.skind == Spec::kSuit) pat.explicit_suits = uint8_t(pat.explicit_suits | (1u << s.suit));
      if (s.single_rank() && s.skind == Spec::kSuit) {
        const int card = 4 * std::countr_zero(s.ranks) + s.suit;
        if ((seen >> card) & 1) fail(off, len, card_string(Card(card)) + " appears twice");
        seen |= uint64_t{1} << card;
      }
    }
    // Most selective first: specific cards, single ranks, small sets, variables, suit-only specs.
    const auto cost = [](const Spec& s) {
      int c = 0;
      if (s.rkind == Spec::kRanks) c += s.bracket ? 2 + std::popcount(unsigned(s.ranks)) : 0;
      else if (s.rkind == Spec::kRankVar) c += 20;
      else c += 40;
      if (s.skind == Spec::kAnySuit) c += 1;
      return c;
    };
    for (size_t i = 0; i < pat.specs.size(); ++i)
      if (pat.specs[i].constrains()) pat.order.push_back(uint8_t(i));
    std::stable_sort(pat.order.begin(), pat.order.end(),
                     [&](uint8_t x, uint8_t y) { return cost(pat.specs[x]) < cost(pat.specs[y]); });
    Node n;
    n.kind = Kind::kPattern;
    n.pattern = int(im.patterns.size());
    im.patterns.push_back(std::move(pat));
    n.off = uint32_t(off);
    n.len = uint32_t(len);
    n.warn = true;
    return push(std::move(n));
  }

  [[noreturn]] void holdem_error(size_t off) const {
    const std::string tok(t.substr(off, 3));
    std::string fix = tok.substr(0, 2);
    for (int i = 2; i < k; ++i) fix += '*';
    fail(off, 3, tok + " is a hold'em hand; did you mean " + fix + "?");
  }
};

}  // namespace

PloRangeExpr::PloRangeExpr(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
PloRangeExpr::PloRangeExpr(PloRangeExpr&&) noexcept = default;
PloRangeExpr& PloRangeExpr::operator=(PloRangeExpr&&) noexcept = default;
PloRangeExpr::~PloRangeExpr() = default;

PloRangeExpr PloRangeExpr::parse(std::string_view text, int cards) {
  if (cards < 2 || cards > kMaxHandCards) throw std::invalid_argument("PloRangeExpr: K must be 2 to 6");
  auto im = std::make_unique<Impl>();
  im->k = cards;
  im->text = std::string(text);
  Parser ps{im->text, 0, *im, cards};
  ps.ws();
  if (ps.p >= ps.t.size()) ps.fail(0, uint32_t(text.size()), "the range is empty");
  im->root = ps.parse_union();
  ps.ws();
  if (ps.p < ps.t.size()) {
    if (ps.t[ps.p] == ')') ps.fail(ps.p, 1, "unmatched )");
    ps.fail(ps.p, 1, "expected , : ! or @ before " + ps.shown(ps.p));
  }
  return PloRangeExpr(std::move(im));
}

int PloRangeExpr::cards() const { return impl_->k; }

std::string PloRangeExpr::normalized() const {
  std::string out;
  impl_->print(impl_->root, 0, out);
  return out;
}

const std::vector<PloRangeDiagnostic>& PloRangeExpr::parse_warnings() const { return impl_->warnings; }

PloRangeDiagnostic PloRangeExpr::empty_range_error() const {
  return {PloRangeDiagnostic::kError, 0, uint32_t(impl_->text.size()), "the range matches no hands"};
}

float PloRangeExpr::match(const HoleCards& h) const {
  std::vector<float> v(impl_->nodes.size());
  impl_->eval(h, impl_->needs_class ? preflop_class(h) : 0, v.data());
  return v[size_t(impl_->root)];
}

PloRangeStats PloRangeExpr::scan(void (*sink)(void*, HandIndex, const HoleCards&, float), void* ctx) const {
  const Impl& im = *impl_;
  std::vector<float> v(im.nodes.size());
  std::vector<int> watched;
  for (size_t i = 0; i < im.nodes.size(); ++i)
    if (im.nodes[i].warn) watched.push_back(int(i));
  std::vector<uint64_t> hits(watched.size(), 0);
  PloRangeStats st;
  HandSpace(im.k).for_each_live(0, [&](HandIndex idx, const HoleCards& h) {
    im.eval(h, im.needs_class ? preflop_class(h) : 0, v.data());
    for (size_t j = 0; j < watched.size(); ++j) hits[j] += v[size_t(watched[j])] >= 0;
    const float w = v[size_t(im.root)];
    sink(ctx, idx, h, w);
    if (w > 0) {
      ++st.hands;
      st.weighted += w;
    }
  });
  st.warnings = im.warnings;
  for (size_t j = 0; j < watched.size(); ++j) {
    const Node& n = im.nodes[size_t(watched[j])];
    if (hits[j] || int(watched[j]) == im.root) continue;
    const bool dup = std::any_of(st.warnings.begin(), st.warnings.end(), [&](const PloRangeDiagnostic& d) {
      return d.offset == n.off && d.length == n.len;
    });
    if (!dup)
      st.warnings.push_back({PloRangeDiagnostic::kWarning, n.off, n.len,
                             im.text.substr(n.off, n.len) + " matches no hands"});
  }
  std::stable_sort(st.warnings.begin(), st.warnings.end(),
                   [](const PloRangeDiagnostic& a, const PloRangeDiagnostic& b) { return a.offset < b.offset; });
  return st;
}

PloRangeStats PloRangeExpr::evaluate(std::span<float> out) const {
  if (out.size() < HandSpace(impl_->k).size()) throw std::invalid_argument("PloRangeExpr::evaluate: out too small");
  return scan(
      [](void* ctx, HandIndex i, const HoleCards&, float w) { (*static_cast<std::span<float>*>(ctx))[i] = w > 0 ? w : 0.f; },
      &out);
}

}  // namespace gs
