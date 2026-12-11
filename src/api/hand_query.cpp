// query_hands for K-card engines (PLO package PL6; docs/design/pl6.md §2-§3; contract plo.md §6.3): the
// per-board caches, the PLO filter grammar, grouping, aggregation, sorting and paging, the OmahaSolver
// adapter, and the two gs::api entry points (check_hand_filter, hand_group_keys).
#include "gpusolver/hand_query.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <list>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "gpusolver/solver_omaha.hpp"

namespace gs {

using api::Code;
using api::HandTableField;
using api::HandTablePage;
using api::HandTableQuery;
using api::HandTableRow;
using api::Status;

// ================================================================================================================
// Cache
// ================================================================================================================

struct HandQueryCache::Impl {
  using Item = std::pair<std::string, std::shared_ptr<const Entry>>;
  mutable std::mutex mu;
  std::list<Item> lru;  // most recent first
  std::unordered_map<std::string, std::list<Item>::iterator> map;
  size_t bytes = 0;
  uint64_t hits = 0, misses = 0;
};

HandQueryCache::HandQueryCache(size_t max_bytes) : impl_(std::make_unique<Impl>()), max_bytes_(max_bytes) {}
HandQueryCache::~HandQueryCache() = default;

size_t HandQueryCache::bytes() const {
  std::lock_guard<std::mutex> l(impl_->mu);
  return impl_->bytes;
}
size_t HandQueryCache::entries() const {
  std::lock_guard<std::mutex> l(impl_->mu);
  return impl_->map.size();
}
uint64_t HandQueryCache::hits() const {
  std::lock_guard<std::mutex> l(impl_->mu);
  return impl_->hits;
}
uint64_t HandQueryCache::misses() const {
  std::lock_guard<std::mutex> l(impl_->mu);
  return impl_->misses;
}
void HandQueryCache::clear() {
  std::lock_guard<std::mutex> l(impl_->mu);
  impl_->lru.clear();
  impl_->map.clear();
  impl_->bytes = 0;
}

std::shared_ptr<const HandQueryCache::Entry> HandQueryCache::find(const std::string& key) {
  std::lock_guard<std::mutex> l(impl_->mu);
  const auto it = impl_->map.find(key);
  if (it == impl_->map.end()) {
    ++impl_->misses;
    return nullptr;
  }
  ++impl_->hits;
  impl_->lru.splice(impl_->lru.begin(), impl_->lru, it->second);
  return it->second->second;
}

std::shared_ptr<const HandQueryCache::Entry> HandQueryCache::insert(const std::string& key,
                                                                    std::shared_ptr<const Entry> e) {
  const size_t b = e->bytes() + key.size() + 64;
  std::lock_guard<std::mutex> l(impl_->mu);
  if (const auto it = impl_->map.find(key); it != impl_->map.end()) {
    // Built twice by two threads: keep the first (equal content), return it.
    impl_->lru.splice(impl_->lru.begin(), impl_->lru, it->second);
    return it->second->second;
  }
  if (b > max_bytes_) return e;  // larger than the bound: used, not kept
  while (!impl_->lru.empty() && impl_->bytes + b > max_bytes_) {
    const auto& last = impl_->lru.back();
    impl_->bytes -= last.second->bytes() + last.first.size() + 64;
    impl_->map.erase(last.first);
    impl_->lru.pop_back();
  }
  impl_->lru.emplace_front(key, e);
  impl_->map[key] = impl_->lru.begin();
  impl_->bytes += b;
  return e;
}

namespace {

// ---- Cache entries ----

struct ListFacts final : HandQueryCache::Entry {
  std::vector<uint8_t> pair, suits, high, second;
  std::vector<uint32_t> iso;  // preflop class
  size_t bytes() const override { return pair.size() * 4 + iso.size() * 4; }
};

struct BoardFacts final : HandQueryCache::Entry {
  std::vector<uint8_t> made, draw;  // PloMade id (kPloNoCategory for blocked), PloDrawClass id
  std::vector<uint16_t> flags;      // PloDrawFlag bits
  size_t bytes() const override { return made.size() * 4; }
};

struct BoardIso final : HandQueryCache::Entry {
  std::vector<uint32_t> group;  // per hand: dense group id (UINT32_MAX for blocked hands)
  std::vector<uint64_t> index;  // per group: the RoundIndexer({K, n}) index, ascending
  size_t bytes() const override { return group.size() * 4 + index.size() * 8; }
};

struct Bits final : HandQueryCache::Entry {
  std::vector<uint64_t> w;
  bool get(size_t i) const { return (w[i >> 6] >> (i & 63)) & 1; }
  void set(size_t i) { w[i >> 6] |= uint64_t(1) << (i & 63); }
  explicit Bits(size_t n = 0) : w((n + 63) / 64, 0) {}
  size_t bytes() const override { return w.size() * 8; }
};

uint64_t list_key(const HandQueryView& v) {
  if (v.hands_key) return v.hands_key;
  uint64_t h = 1469598103934665603ull ^ uint64_t(v.hands->k);
  for (const HandIndex id : v.hands->ids) h = (h ^ id) * 1099511628211ull;
  return h ? h : 1;
}

std::string hex(uint64_t x) {
  char buf[17];
  const auto r = std::to_chars(buf, buf + 16, x, 16);
  return std::string(buf, r.ptr);
}

template <class T, class Build>
std::shared_ptr<const T> cached(HandQueryCache& c, const std::string& key, Build&& build) {
  if (auto e = c.find(key)) return std::static_pointer_cast<const T>(e);
  std::shared_ptr<const HandQueryCache::Entry> built = build();
  return std::static_pointer_cast<const T>(c.insert(key, std::move(built)));
}

std::shared_ptr<const ListFacts> list_facts(HandQueryCache& c, const HandSet& hs, uint64_t lk) {
  return cached<ListFacts>(c, "L|" + std::to_string(hs.k) + "|" + hex(lk), [&] {
    auto f = std::make_shared<ListFacts>();
    const size_t n = size_t(hs.size());
    f->pair.resize(n), f->suits.resize(n), f->high.resize(n), f->second.resize(n), f->iso.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const HandShape s = hand_shape(hs.cards[i]);
      f->pair[i] = uint8_t(s.pair), f->suits[i] = uint8_t(s.suits), f->high[i] = s.high,
      f->second[i] = s.second;
      f->iso[i] = preflop_class(hs.cards[i]);
    }
    return f;
  });
}

CardMask board_mask(std::span<const Card> b) {
  CardMask m = 0;
  for (const Card c : b) m |= card_bit(c);
  return m;
}

std::shared_ptr<const BoardFacts> board_facts(HandQueryCache& c, const HandSet& hs, uint64_t lk,
                                              std::span<const Card> board) {
  return cached<BoardFacts>(
      c, "B|" + std::to_string(hs.k) + "|" + hex(lk) + "|" + hex(board_mask(board)), [&] {
        auto f = std::make_shared<BoardFacts>();
        const OmahaBoardClassifier cl(board);
        const size_t n = size_t(hs.size());
        f->made.resize(n), f->draw.resize(n), f->flags.resize(n);
        for (size_t i = 0; i < n; ++i) {
          const PloHandCategory h = cl.classify(hs.cards[i]);
          f->made[i] = h.made, f->flags[i] = h.draws, f->draw[i] = uint8_t(plo_draw_class_of(h.draws));
        }
        return f;
      });
}

const RoundIndexer& board_indexer(int k, int n) {
  static std::mutex mu;
  static std::array<std::array<std::unique_ptr<RoundIndexer>, 6>, 7> ix;
  std::lock_guard<std::mutex> l(mu);
  auto& p = ix[size_t(k)][size_t(n)];
  if (!p) p = std::make_unique<RoundIndexer>(RoundSpec{uint8_t(k), uint8_t(n)});
  return *p;
}

std::shared_ptr<const BoardIso> board_iso(HandQueryCache& c, const HandSet& hs, uint64_t lk,
                                          std::span<const Card> board) {
  return cached<BoardIso>(c, "I|" + std::to_string(hs.k) + "|" + hex(lk) + "|" + hex(board_mask(board)), [&] {
    auto f = std::make_shared<BoardIso>();
    const RoundIndexer& ix = board_indexer(hs.k, int(board.size()));
    const CardMask bm = board_mask(board);
    const size_t n = size_t(hs.size());
    std::vector<uint64_t> id(n, UINT64_MAX);
    std::array<Card, 11> cards{};
    for (size_t i = 0; i < n; ++i) {
      if (hs.masks[i] & bm) continue;
      for (int j = 0; j < hs.k; ++j) cards[size_t(j)] = hs.cards[i].c[size_t(j)];
      for (size_t j = 0; j < board.size(); ++j) cards[size_t(hs.k) + j] = board[j];
      id[i] = ix.index(std::span<const Card>(cards.data(), size_t(hs.k) + board.size()));
    }
    f->index = id;
    std::sort(f->index.begin(), f->index.end());
    f->index.erase(std::unique(f->index.begin(), f->index.end()), f->index.end());
    if (!f->index.empty() && f->index.back() == UINT64_MAX) f->index.pop_back();
    f->group.assign(n, UINT32_MAX);
    for (size_t i = 0; i < n; ++i)
      if (id[i] != UINT64_MAX)
        f->group[i] = uint32_t(std::lower_bound(f->index.begin(), f->index.end(), id[i]) - f->index.begin());
    return f;
  });
}

// ================================================================================================================
// The PLO filter grammar (pl6.md §3.4)
// ================================================================================================================

constexpr std::string_view kRanks = "23456789TJQKA";

int made_id(std::string_view k) {
  for (const auto& d : plo_made_defs())
    if (d.key == k) return d.id;
  return -1;
}
int draw_id(std::string_view k) {
  for (const auto& d : plo_draw_class_defs())
    if (d.key == k) return d.id;
  return -1;
}
int flag_bit(std::string_view k) {
  for (const auto& d : plo_draw_flag_defs())
    if (d.key == k) return d.id;
  return -1;
}
bool category_key(std::string_view w) { return made_id(w) >= 0 || draw_id(w) >= 0 || flag_bit(w) >= 0; }

struct Tok {
  enum class T : uint8_t { kEnd, kLParen, kRParen, kNot, kAnd, kOr, kCmp, kWord, kQuoted, kBrace, kBad };
  T t = T::kEnd;
  std::string text;
  uint32_t pos = 0, len = 0;
};

bool word_char(char c) {
  return !std::isspace(static_cast<unsigned char>(c)) && c != '(' && c != ')' && c != '!' && c != '&' &&
         c != '|' && c != '<' && c != '>' && c != '=' && c != '"' && c != '{' && c != '}';
}

std::vector<Tok> tokenize(std::string_view s) {
  std::vector<Tok> out;
  size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    Tok t;
    t.pos = uint32_t(i);
    if (c == '(') {
      t.t = Tok::T::kLParen, ++i;
    } else if (c == ')') {
      t.t = Tok::T::kRParen, ++i;
    } else if (c == '!') {
      t.t = Tok::T::kNot, ++i;
    } else if (c == '&') {
      t.t = Tok::T::kAnd;
      i += i + 1 < s.size() && s[i + 1] == '&' ? 2 : 1;
    } else if (c == '|') {
      t.t = Tok::T::kOr;
      i += i + 1 < s.size() && s[i + 1] == '|' ? 2 : 1;
    } else if (c == '<' || c == '>' || c == '=') {
      t.t = Tok::T::kCmp;
      t.text = std::string(1, c);
      ++i;
      if (i < s.size() && s[i] == '=') t.text += '=', ++i;
    } else if (c == '"' || c == '{') {
      const char close = c == '"' ? '"' : '}';
      const size_t end = s.find(close, i + 1);
      if (end == std::string_view::npos) {
        t.t = Tok::T::kBad;
        t.text = c == '"' ? "missing closing quote" : "missing closing '}'";
        t.len = 1;
        i = s.size();
      } else {
        t.t = c == '"' ? Tok::T::kQuoted : Tok::T::kBrace;
        t.text = std::string(s.substr(i + 1, end - i - 1));
        i = end + 1;
      }
    } else if (c == '}') {
      t.t = Tok::T::kBad;
      t.text = "unmatched '}'";
      ++i;
    } else {
      size_t j = i;
      while (j < s.size() && word_char(s[j])) ++j;
      t.t = Tok::T::kWord;
      t.text = std::string(s.substr(i, j - i));
      i = j;
    }
    t.len = std::max<uint32_t>(t.len, uint32_t(i - t.pos));
    out.push_back(std::move(t));
  }
  Tok e;
  e.pos = uint32_t(s.size());
  out.push_back(e);
  return out;
}

struct FNode {
  enum class Op : uint8_t { kAnd, kOr, kNot, kMade, kDraw, kFlag, kEquity, kEv, kPl2 };
  Op op = Op::kAnd;
  std::vector<FNode> kids;
  int id = 0;                      // kMade / kDraw: id; kFlag: bit; kPl2: index into the terms
  double lo = -1e300, hi = 1e300;  // kEquity / kEv
  bool lo_incl = true, hi_incl = false;
};

struct Pl2Term {
  std::string normalized;
  std::shared_ptr<const PloRangeExpr> expr;
};

struct CompiledFilter {
  std::optional<FNode> root;  // nullopt: no clause
  std::vector<Pl2Term> pl2;
  uint32_t reads = 0;  // 1 categories, 2 equity, 4 ev
  bool whole_pl2 = false;
  std::string normalized;
  std::vector<PloRangeDiagnostic> warnings;
};

struct FilterError {
  PloRangeDiagnostic d;
};

class FilterParser {
 public:
  FilterParser(std::string_view text, int k) : text_(text), k_(k), toks_(tokenize(text)) {}

  CompiledFilter parse() {
    CompiledFilter out;
    if (toks_.front().t == Tok::T::kEnd) return out;
    if (whole_pl2()) {
      out.whole_pl2 = true;
      out.root = pl2_term(std::string(text_), 0, out);
      out.normalized = out.pl2.front().normalized;
      return out;
    }
    FNode e = expr(out);
    if (peek().t != Tok::T::kEnd) {
      const Tok& t = peek();
      fail(t.t == Tok::T::kRParen ? "unmatched ')'" : "expected '&&' or '||'", t.pos, t.len);
    }
    out.normalized = print(e, out, 0);
    out.root = std::move(e);
    return out;
  }

 private:
  [[noreturn]] void fail(const std::string& msg, uint32_t pos, uint32_t len) {
    throw FilterError{{PloRangeDiagnostic::kError, pos, len, msg}};
  }
  const Tok& peek() const { return toks_[at_]; }

  // plo_ui.md §6.1: the whole box is PL2 unless an outer-grammar token appears.
  bool whole_pl2() const {
    if (text_.find("&&") != std::string_view::npos || text_.find("||") != std::string_view::npos)
      return false;
    for (size_t i = 0; i < toks_.size(); ++i) {
      const Tok& t = toks_[i];
      if (t.t == Tok::T::kBrace || t.t == Tok::T::kQuoted || t.t == Tok::T::kCmp || t.t == Tok::T::kAnd ||
          t.t == Tok::T::kOr)
        return false;
      if (t.t == Tok::T::kBad && t.text != "unmatched '}'") return false;
      if (t.t != Tok::T::kWord) continue;
      const std::string_view w = t.text;
      if (w.starts_with("made:") || w.starts_with("draw:") || w.starts_with("flag:")) return false;
      if ((w == "eq" || w == "ev") && i + 1 < toks_.size() && toks_[i + 1].t == Tok::T::kCmp) return false;
      if (category_key(w)) return false;
    }
    return true;
  }

  FNode pl2_term(const std::string& body, uint32_t base, CompiledFilter& out) {
    try {
      auto e = std::make_shared<PloRangeExpr>(PloRangeExpr::parse(body, k_));
      for (PloRangeDiagnostic w : e->parse_warnings()) {
        w.offset += base;
        out.warnings.push_back(std::move(w));
      }
      FNode n;
      n.op = FNode::Op::kPl2;
      n.id = int(out.pl2.size());
      out.pl2.push_back({e->normalized(), std::move(e)});
      return n;
    } catch (const PloRangeError& err) {
      fail(err.what(), base + err.offset(), err.length());
    }
  }

  FNode expr(CompiledFilter& out) {
    FNode left = conj(out);
    if (peek().t != Tok::T::kOr) return left;
    FNode n;
    n.op = FNode::Op::kOr;
    n.kids.push_back(std::move(left));
    while (peek().t == Tok::T::kOr) {
      ++at_;
      n.kids.push_back(conj(out));
    }
    return n;
  }
  FNode conj(CompiledFilter& out) {
    FNode left = unary(out);
    if (peek().t != Tok::T::kAnd) return left;
    FNode n;
    n.op = FNode::Op::kAnd;
    n.kids.push_back(std::move(left));
    while (peek().t == Tok::T::kAnd) {
      ++at_;
      n.kids.push_back(unary(out));
    }
    return n;
  }
  FNode unary(CompiledFilter& out) {
    const Tok& t = peek();
    if (t.t == Tok::T::kNot) {
      ++at_;
      FNode n;
      n.op = FNode::Op::kNot;
      n.kids.push_back(unary(out));
      return n;
    }
    if (t.t == Tok::T::kLParen) {
      ++at_;
      FNode e = expr(out);
      if (peek().t != Tok::T::kRParen) fail("expected ')'", peek().pos, peek().len);
      ++at_;
      return e;
    }
    return term(out);
  }
  FNode term(CompiledFilter& out) {
    const Tok t = peek();
    switch (t.t) {
      case Tok::T::kBad:
        fail(t.text, t.pos, t.len);
      case Tok::T::kQuoted:
        fail("custom groups are not available for PLO yet", t.pos, t.len);
      case Tok::T::kBrace: {
        ++at_;
        std::string body = t.text;
        if (body.find_first_not_of(" \t\r\n") == std::string::npos) fail("empty braces", t.pos, t.len);
        return pl2_term(body, t.pos + 1, out);
      }
      case Tok::T::kWord:
        break;
      case Tok::T::kEnd:
        fail("expected a term", t.pos, 0);
      default:
        fail("unexpected '" + std::string(text_.substr(t.pos, t.len)) + "'", t.pos, t.len);
    }
    ++at_;
    const std::string& w = t.text;
    FNode n;
    if ((w == "eq" || w == "ev") && peek().t == Tok::T::kCmp) {
      const Tok op = peek();
      ++at_;
      const Tok num = peek();
      double v = 0;
      bool okv = false;
      if (num.t == Tok::T::kWord) {
        const auto r = std::from_chars(num.text.data(), num.text.data() + num.text.size(), v);
        okv = r.ec == std::errc() && r.ptr == num.text.data() + num.text.size() && std::isfinite(v);
      }
      if (!okv) fail("expected a number after '" + w + " " + op.text + "'", num.pos, num.len);
      ++at_;
      n.op = w == "eq" ? FNode::Op::kEquity : FNode::Op::kEv;
      out.reads |= w == "eq" ? 2u : 4u;
      if (op.text == ">")
        n.lo = v, n.lo_incl = false;
      else if (op.text == ">=")
        n.lo = v, n.lo_incl = true;
      else if (op.text == "<")
        n.hi = v, n.hi_incl = false;
      else if (op.text == "<=")
        n.hi = v, n.hi_incl = true;
      else
        fail("use <, <=, > or >= after '" + w + "'", op.pos, op.len);
      return n;
    }
    auto prefixed = [&](std::string_view p) {
      return w.size() > p.size() && std::string_view(w).starts_with(p);
    };
    if (prefixed("made:")) {
      n.op = FNode::Op::kMade, n.id = made_id(std::string_view(w).substr(5));
      if (n.id < 0) fail("unknown made category '" + w.substr(5) + "'", t.pos + 5, t.len - 5);
    } else if (prefixed("draw:")) {
      n.op = FNode::Op::kDraw, n.id = draw_id(std::string_view(w).substr(5));
      if (n.id < 0) fail("unknown draw '" + w.substr(5) + "'", t.pos + 5, t.len - 5);
    } else if (prefixed("flag:")) {
      n.op = FNode::Op::kFlag, n.id = flag_bit(std::string_view(w).substr(5));
      if (n.id < 0) fail("unknown draw flag '" + w.substr(5) + "'", t.pos + 5, t.len - 5);
    } else if (made_id(w) >= 0) {
      n.op = FNode::Op::kMade, n.id = made_id(w);
    } else if (draw_id(w) >= 0) {
      n.op = FNode::Op::kDraw, n.id = draw_id(w);
    } else if (flag_bit(w) >= 0) {
      n.op = FNode::Op::kFlag, n.id = flag_bit(w);
    } else {
      // A one-word PL2 expression ("AA**:$ds") is a term too; anything else names the braces.
      try {
        (void)PloRangeExpr::parse(w, k_);
      } catch (const PloRangeError&) {
        fail("unknown name '" + w + "' (a PLO hand expression goes in braces: {" + w + "})", t.pos, t.len);
      }
      return pl2_term(w, t.pos, out);
    }
    out.reads |= 1u;
    return n;
  }

  static std::string num(double v) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
  }
  // Canonical text: prefixed keys, braces around PL2 terms, parentheses only where needed.
  std::string print(const FNode& n, const CompiledFilter& out, int parent_prec) const {
    switch (n.op) {
      case FNode::Op::kOr:
      case FNode::Op::kAnd: {
        const int prec = n.op == FNode::Op::kOr ? 1 : 2;
        std::string s;
        for (const auto& k : n.kids)
          s += (s.empty() ? "" : prec == 1 ? " || " : " && ") + print(k, out, prec);
        return prec < parent_prec ? "(" + s + ")" : s;
      }
      case FNode::Op::kNot:
        return "!" + print(n.kids.front(), out, 3);
      case FNode::Op::kMade:
        return "made:" + std::string(plo_made_defs()[size_t(n.id)].key);
      case FNode::Op::kDraw:
        return "draw:" + std::string(plo_draw_class_defs()[size_t(n.id)].key);
      case FNode::Op::kFlag:
        return "flag:" + std::string(plo_draw_flag_defs()[size_t(n.id)].key);
      case FNode::Op::kEquity:
      case FNode::Op::kEv: {
        const std::string w = n.op == FNode::Op::kEquity ? "eq" : "ev";
        if (n.lo > -1e299) return w + (n.lo_incl ? " >= " : " > ") + num(n.lo);
        return w + (n.hi_incl ? " <= " : " < ") + num(n.hi);
      }
      case FNode::Op::kPl2:
        return "{" + out.pl2[size_t(n.id)].normalized + "}";
    }
    return "";
  }

  std::string_view text_;
  int k_;
  std::vector<Tok> toks_;
  size_t at_ = 0;
};

// Throws FilterError.
CompiledFilter compile_filter(const std::string& text, int k) { return FilterParser(text, k).parse(); }

// ---- Evaluation ----

struct HandFacts {
  const BoardFacts* board = nullptr;
  std::span<const float> equity, ev;
  double pot = 0;
  std::vector<std::shared_ptr<const Bits>> pl2;  // per PL2 term: over the list positions
};

bool in_range(const FNode& t, double x) {
  if (t.lo > -1e299 && (t.lo_incl ? x < t.lo : x <= t.lo)) return false;
  if (t.hi < 1e299 && (t.hi_incl ? x > t.hi : x >= t.hi)) return false;
  return true;
}

bool eval(const FNode& n, const HandFacts& f, size_t i) {
  switch (n.op) {
    case FNode::Op::kAnd:
      for (const auto& k : n.kids)
        if (!eval(k, f, i)) return false;
      return true;
    case FNode::Op::kOr:
      for (const auto& k : n.kids)
        if (eval(k, f, i)) return true;
      return false;
    case FNode::Op::kNot:
      return !eval(n.kids.front(), f, i);
    case FNode::Op::kMade:
      return f.board && f.board->made[i] == n.id;
    case FNode::Op::kDraw:
      return f.board && f.board->made[i] != kPloNoCategory && f.board->draw[i] == n.id;
    case FNode::Op::kFlag:
      return f.board && f.board->made[i] != kPloNoCategory && (f.board->flags[i] >> n.id & 1);
    case FNode::Op::kEquity:
      return !f.equity.empty() && in_range(n, 100.0 * double(f.equity[i]));
    case FNode::Op::kEv:
      return !f.ev.empty() && f.pot > 0 && in_range(n, 100.0 * double(f.ev[i]) / f.pot);
    case FNode::Op::kPl2:
      return f.pl2[size_t(n.id)]->get(i);
  }
  return false;
}

// A PL2 term's members among the listed hands (pl6.md §3.1): K <= 4 through a dense bitset over the space
// (one evaluate per expression, shared by every list), larger K by matching the listed hands.
std::shared_ptr<const Bits> pl2_bits(HandQueryCache& c, const HandSet& hs, uint64_t lk, const Pl2Term& t) {
  const size_t n = size_t(hs.size());
  if (hs.k <= 4) {
    auto dense = cached<Bits>(c, "P|" + std::to_string(hs.k) + "|" + t.normalized, [&] {
      const HandSpace space(hs.k);
      std::vector<float> w(space.size());
      t.expr->evaluate(w);
      auto b = std::make_shared<Bits>(w.size());
      for (size_t i = 0; i < w.size(); ++i)
        if (w[i] > 0) b->set(i);
      return b;
    });
    auto b = std::make_shared<Bits>(n);
    for (size_t i = 0; i < n; ++i)
      if (dense->get(hs.ids[i])) b->set(i);
    return b;
  }
  return cached<Bits>(c, "Q|" + std::to_string(hs.k) + "|" + hex(lk) + "|" + t.normalized, [&] {
    auto b = std::make_shared<Bits>(n);
    for (size_t i = 0; i < n; ++i)
      if (t.expr->match(hs.cards[i]) > 0) b->set(i);
    return b;
  });
}

// ================================================================================================================
// Group keys
// ================================================================================================================

enum class GKey : uint8_t { kPair, kHigh, kTop2, kSuits, kIso, kHand, kMade, kDraw, kIsoBoard };
constexpr std::array<std::string_view, 9> kKeyNames{"pair", "high", "top2", "suits",    "iso",
                                                    "hand", "made", "draw", "iso_board"};

std::optional<GKey> parse_gkey(std::string_view s) {
  for (size_t i = 0; i < kKeyNames.size(); ++i)
    if (kKeyNames[i] == s) return GKey(i);
  return std::nullopt;
}
bool needs_board(GKey g) { return g == GKey::kMade || g == GKey::kDraw; }
bool needs_list(GKey g) {
  return g == GKey::kPair || g == GKey::kHigh || g == GKey::kTop2 || g == GKey::kSuits || g == GKey::kIso;
}

constexpr std::array<std::string_view, 5> kPairLabels{"No pair", "One pair", "Two pair", "Trips", "Quads"};
constexpr std::array<std::string_view, 6> kSuitLabels{"Rainbow",         "Single-suited", "Double-suited",
                                                      "Three of a suit", "Monotone",      "Triple-suited"};

std::optional<uint64_t> parse_u64(std::string_view s) {
  uint64_t v = 0;
  if (s.empty()) return std::nullopt;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
  return v;
}

// The ordinal of a key value text ("one_pair", "A", "AK", "1234"), or nullopt.
std::optional<uint64_t> parse_value(GKey g, std::string_view v) {
  switch (g) {
    case GKey::kPair:
      for (int i = 0; i < 5; ++i)
        if (pair_class_key(PairClass(i)) == v) return uint64_t(i);
      return std::nullopt;
    case GKey::kSuits:
      for (int i = 0; i < 6; ++i)
        if (suit_class_key(SuitClass(i)) == v) return uint64_t(i);
      return std::nullopt;
    case GKey::kHigh: {
      const size_t r = v.size() == 1 ? kRanks.find(v[0]) : std::string_view::npos;
      return r == std::string_view::npos ? std::nullopt : std::optional<uint64_t>(r);
    }
    case GKey::kTop2: {
      if (v.size() != 2) return std::nullopt;
      const size_t a = kRanks.find(v[0]), b = kRanks.find(v[1]);
      if (a == std::string_view::npos || b == std::string_view::npos || b > a) return std::nullopt;
      return uint64_t(a * 13 + b);
    }
    case GKey::kMade: {
      const int id = made_id(v);
      return id < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(id));
    }
    case GKey::kDraw: {
      const int id = draw_id(v);
      return id < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(id));
    }
    case GKey::kIso:
    case GKey::kHand:
    case GKey::kIsoBoard:
      return parse_u64(v);
  }
  return std::nullopt;
}

std::string value_text(GKey g, uint64_t o) {
  switch (g) {
    case GKey::kPair:
      return std::string(pair_class_key(PairClass(o)));
    case GKey::kSuits:
      return std::string(suit_class_key(SuitClass(o)));
    case GKey::kHigh:
      return std::string(1, kRanks[size_t(o)]);
    case GKey::kTop2:
      return std::string{kRanks[size_t(o / 13)], kRanks[size_t(o % 13)]};
    case GKey::kMade:
      return std::string(plo_made_defs()[size_t(o)].key);
    case GKey::kDraw:
      return std::string(plo_draw_class_defs()[size_t(o)].key);
    default:
      return std::to_string(o);
  }
}

// The suit-variable pattern of a hand's preflop class: the smallest text over the 24 suit permutations, cards
// by rank descending then suit; suits named x y z w in order (AxAyKxKy). A PL2 pattern matching exactly the
// class.
std::string class_pattern(const HoleCards& h) {
  static constexpr char kVar[4] = {'x', 'y', 'z', 'w'};
  std::array<int, 4> perm{0, 1, 2, 3};
  std::string best;
  do {
    std::array<std::pair<int, int>, kMaxHandCards> c{};
    for (int i = 0; i < h.k; ++i)
      c[size_t(i)] = {rank_of(h.c[size_t(i)]), perm[size_t(suit_of(h.c[size_t(i)]))]};
    std::sort(c.begin(), c.begin() + h.k,
              [](auto a, auto b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    std::string s;
    for (int i = 0; i < h.k; ++i) s += kRanks[size_t(c[size_t(i)].first)], s += kVar[c[size_t(i)].second];
    if (best.empty() || s < best) best = std::move(s);
  } while (std::next_permutation(perm.begin(), perm.end()));
  return best;
}

std::string label_of(GKey g, uint64_t o, const HoleCards& rep) {
  switch (g) {
    case GKey::kPair:
      return std::string(kPairLabels[size_t(o)]);
    case GKey::kSuits:
      return std::string(kSuitLabels[size_t(o)]);
    case GKey::kHigh:
      return std::string(1, kRanks[size_t(o)]) + " high";
    case GKey::kTop2:
      return value_text(g, o);
    case GKey::kMade:
      return std::string(plo_made_defs()[size_t(o)].label);
    case GKey::kDraw:
      return std::string(plo_draw_class_defs()[size_t(o)].label);
    case GKey::kIso:
      return class_pattern(rep);
    case GKey::kHand:
    case GKey::kIsoBoard:
      return hole_cards_string(rep);
  }
  return "";
}

struct Facts {
  const HandSet* hs = nullptr;
  std::shared_ptr<const ListFacts> list;
  std::shared_ptr<const BoardFacts> board;
  std::shared_ptr<const BoardIso> iso_board;
  uint64_t ordinal(GKey g, size_t i) const {
    switch (g) {
      case GKey::kPair:
        return list->pair[i];
      case GKey::kHigh:
        return list->high[i];
      case GKey::kTop2:
        return uint64_t(list->high[i]) * 13 + list->second[i];
      case GKey::kSuits:
        return list->suits[i];
      case GKey::kIso:
        return list->iso[i];
      case GKey::kHand:
        return hs->ids[i];
      case GKey::kMade:
        return board->made[i];
      case GKey::kDraw:
        return board->draw[i];
      case GKey::kIsoBoard:
        return iso_board->group[i] == UINT32_MAX ? UINT64_MAX : iso_board->index[iso_board->group[i]];
    }
    return 0;
  }
};

uint64_t domain(GKey g, int k) {
  switch (g) {
    case GKey::kPair:
      return 5;
    case GKey::kHigh:
      return 13;
    case GKey::kTop2:
      return 169;
    case GKey::kSuits:
      return 6;
    case GKey::kMade:
      return kNumPloMade;
    case GKey::kDraw:
      return kNumPloDrawClasses;
    case GKey::kIso:
      return preflop_class_count(k);
    default:
      return 0;  // unbounded: hand, iso_board
  }
}

// ================================================================================================================
// Aggregation
// ================================================================================================================

struct Inputs {
  const HandQueryView* v = nullptr;
  size_t n = 0, na = 0;
  bool strat = false, ev = false, eq = false, aev = false;                     // provided by the view
  bool need_freq = false, need_aev = false, need_ev = false, need_eq = false;  // asked (fields or sort)
};

// Rows as columns (one allocation per column, not per row).
struct Rows {
  size_t na = 0;
  bool freq = false, aev = false;
  std::vector<uint64_t> order;
  std::vector<uint32_t> rep, hands;
  std::vector<double> combos, reach, w, wev, weq, rs, ws, wsa;
  Rows(const Inputs& in) : na(in.na), freq(in.need_freq), aev(in.need_aev) {}
  size_t size() const { return order.size(); }
  // Rows with these orders and representatives, all sums zero.
  void init(std::vector<uint64_t> o, std::vector<uint32_t> r) {
    const size_t m = o.size();
    order = std::move(o), rep = std::move(r);
    hands.assign(m, 0);
    combos.assign(m, 0), reach.assign(m, 0), w.assign(m, 0), wev.assign(m, 0), weq.assign(m, 0);
    if (freq) rs.assign(m * na, 0.0);
    if (aev) ws.assign(m * na, 0.0), wsa.assign(m * na, 0.0);
  }
  uint32_t add_row(uint64_t o, uint32_t r) {
    order.push_back(o), rep.push_back(r), hands.push_back(0);
    combos.push_back(0), reach.push_back(0), w.push_back(0), wev.push_back(0), weq.push_back(0);
    if (freq) rs.resize(rs.size() + na, 0.0);
    if (aev) ws.resize(ws.size() + na, 0.0), wsa.resize(wsa.size() + na, 0.0);
    return uint32_t(order.size() - 1);
  }
};

inline void add(Rows& R, uint32_t r, const Inputs& in, size_t i) {
  const HandQueryView& v = *in.v;
  const double re = v.reach[i];
  const double w = v.matchups.empty() ? re : re * double(v.matchups[i]);
  ++R.hands[r];
  R.combos[r] += v.hands->weights[i];
  R.reach[r] += re;
  R.w[r] += w;
  if (in.need_ev) R.wev[r] += w * double(v.ev[i]);
  if (in.need_eq) R.weq[r] += w * double(v.equity[i]);
  if (in.need_freq || in.need_aev) {
    const size_t base = size_t(r) * in.na;
    for (size_t k = 0; k < in.na; ++k) {
      const double s = v.strategy[k * in.n + i];
      if (in.need_freq) R.rs[base + k] += re * s;
      if (in.need_aev) {
        R.ws[base + k] += w * s;
        R.wsa[base + k] += w * s * double(v.action_ev[k * in.n + i]);
      }
    }
  }
}

// The sum of every row, in row order (the totals of a grouped level).
void sum_rows(const Rows& R, Rows& T) {
  const uint32_t t = T.add_row(0, R.size() ? R.rep[0] : 0);
  for (size_t r = 0; r < R.size(); ++r) {
    T.hands[t] += R.hands[r], T.combos[t] += R.combos[r], T.reach[t] += R.reach[r], T.w[t] += R.w[r];
    T.wev[t] += R.wev[r], T.weq[t] += R.weq[r];
    for (size_t k = 0; k < T.rs.size(); ++k) T.rs[k] += R.rs[r * R.na + k];
    for (size_t k = 0; k < T.ws.size(); ++k) T.ws[k] += R.ws[r * R.na + k], T.wsa[k] += R.wsa[r * R.na + k];
  }
}

double row_ev(const Rows& R, size_t r, const Inputs& in) {
  return in.need_ev && R.w[r] > 0 ? R.wev[r] / R.w[r] : 0;
}
double row_eq(const Rows& R, size_t r, const Inputs& in) {
  return in.need_eq && R.w[r] > 0 ? R.weq[r] / R.w[r] : 0;
}

HandTableRow finish(const Rows& R, size_t r, const Inputs& in, uint32_t fields, double pot) {
  HandTableRow out;
  out.hands = R.hands[r], out.combos = R.combos[r], out.reach = R.reach[r], out.order = R.order[r];
  auto want = [&](HandTableField f) { return (fields & uint32_t(f)) != 0; };
  if (in.need_freq && want(HandTableField::kFreq)) {
    out.freq.resize(in.na);
    for (size_t k = 0; k < in.na; ++k) out.freq[k] = R.reach[r] > 0 ? R.rs[r * in.na + k] / R.reach[r] : 0;
  }
  if (in.need_aev && want(HandTableField::kActionEv)) {
    out.action_ev.resize(in.na);
    for (size_t k = 0; k < in.na; ++k) {
      const double ws = R.ws[r * in.na + k];
      out.action_ev[k] = ws > 0 ? R.wsa[r * in.na + k] / ws : 0;
    }
  }
  const double ev = row_ev(R, r, in), eq = row_eq(R, r, in);
  if (want(HandTableField::kEv)) out.ev = ev;
  if (want(HandTableField::kEquity)) out.equity = eq;
  if (want(HandTableField::kEqr) && in.need_ev && in.need_eq)
    out.eqr = eq > 0 && pot > 0 ? ev / (eq * pot) : 0;
  return out;
}

// Sort value of a row (pl6.md §2.5).
struct SortSpec {
  enum class K : uint8_t {
    kLabel,
    kHands,
    kCombos,
    kReach,
    kFreq,
    kEv,
    kActionEv,
    kEquity,
    kEqr
  } k = K::kReach;
  size_t action = 0;
};

double sort_value(const SortSpec& s, const Rows& R, size_t r, const Inputs& in, double pot) {
  switch (s.k) {
    case SortSpec::K::kLabel:
      return 0;
    case SortSpec::K::kHands:
      return R.hands[r];
    case SortSpec::K::kCombos:
      return R.combos[r];
    case SortSpec::K::kReach:
      return R.reach[r];
    case SortSpec::K::kFreq:
      return in.need_freq && R.reach[r] > 0 ? R.rs[r * in.na + s.action] / R.reach[r] : 0;
    case SortSpec::K::kEv:
      return row_ev(R, r, in);
    case SortSpec::K::kActionEv: {
      if (!in.need_aev) return 0;
      const double ws = R.ws[r * in.na + s.action];
      return ws > 0 ? R.wsa[r * in.na + s.action] / ws : 0;
    }
    case SortSpec::K::kEquity:
      return row_eq(R, r, in);
    case SortSpec::K::kEqr: {
      const double ev = row_ev(R, r, in), eq = row_eq(R, r, in);
      return eq > 0 && pot > 0 ? ev / (eq * pot) : 0;
    }
  }
  return 0;
}

// The value a one-hand row would show (the same arithmetic as add + finish on a fresh row: 0 + x == x).
double hand_value(const SortSpec& s, const Inputs& in, size_t i, double pot) {
  const HandQueryView& v = *in.v;
  const double re = v.reach[i];
  const double w = v.matchups.empty() ? re : re * double(v.matchups[i]);
  auto ev = [&] { return in.need_ev && w > 0 ? (w * double(v.ev[i])) / w : 0.0; };
  auto eq = [&] { return in.need_eq && w > 0 ? (w * double(v.equity[i])) / w : 0.0; };
  switch (s.k) {
    case SortSpec::K::kLabel:
      return 0;
    case SortSpec::K::kHands:
      return 1;
    case SortSpec::K::kCombos:
      return v.hands->weights[i];
    case SortSpec::K::kReach:
      return re;
    case SortSpec::K::kFreq:
      return in.need_freq && re > 0 ? (re * double(v.strategy[s.action * in.n + i])) / re : 0;
    case SortSpec::K::kEv:
      return ev();
    case SortSpec::K::kActionEv: {
      if (!in.need_aev) return 0;
      const double sa = v.strategy[s.action * in.n + i], ws = w * sa;
      return ws > 0 ? (w * sa * double(v.action_ev[s.action * in.n + i])) / ws : 0;
    }
    case SortSpec::K::kEquity:
      return eq();
    case SortSpec::K::kEqr: {
      const double e = ev(), q = eq();
      return q > 0 && pot > 0 ? e / (q * pot) : 0;
    }
  }
  return 0;
}

struct Item {
  double v;
  uint64_t o;
  uint32_t r;  // row (grouped) or hand position (per-hand rows)
};

// Orders items so that [begin, end) holds that slice of the fully sorted sequence, sorted: nth_element, then
// a partial sort. The comparator is a strict total order (ties broken by `o`, unique per row), so the result
// does not depend on the algorithm.
void select_page(std::vector<Item>& items, size_t begin, size_t end, bool label, bool desc) {
  auto less = [label, desc](const Item& a, const Item& b) {
    if (label) return desc ? a.o > b.o : a.o < b.o;
    if (a.v != b.v) return desc ? a.v > b.v : a.v < b.v;
    return a.o < b.o;
  };
  if (begin >= end) return;
  if (begin > 0) std::nth_element(items.begin(), items.begin() + ptrdiff_t(begin), items.end(), less);
  std::partial_sort(items.begin() + ptrdiff_t(begin), items.begin() + ptrdiff_t(end), items.end(), less);
}

HandTablePage fail(Code c, std::string msg, std::string loc) {
  HandTablePage p;
  p.status = {c, std::move(msg), std::move(loc)};
  return p;
}

// Grouped levels with at most this many rows keep every column; larger ones (iso, iso_board) accumulate the
// sort key only and aggregate the page's rows afterwards (pl6.md §3.2).
constexpr size_t kFullRows = 2048;

HandTablePage run_query(const HandQueryView& v, const HandTableQuery& q, HandQueryCache& cache) {
  if (!v.hands) return fail(Code::kInvalidArgument, "the view has no hand list", "");
  const HandSet& hs = *v.hands;
  const size_t n = size_t(hs.size());
  const int k = hole_cards(v.variant);
  if (hs.k != k) return fail(Code::kInvalidArgument, "the hand list's K does not match the variant", "");
  if (v.board.size() < 3 || v.board.size() > 5)
    return fail(Code::kInvalidArgument, "the board must have 3 to 5 cards", "");
  const size_t na = v.actions.size();
  if (v.reach.size() != n || (!v.matchups.empty() && v.matchups.size() != n) ||
      (!v.ev.empty() && v.ev.size() != n) || (!v.equity.empty() && v.equity.size() != n) ||
      (!v.strategy.empty() && v.strategy.size() != na * n) ||
      (!v.action_ev.empty() && v.action_ev.size() != na * n))
    return fail(Code::kInvalidArgument, "per-hand arrays do not match the hand list", "");
  const bool holdem = v.variant == Variant::kNlhe;

  // ---- Validate the query ----
  if (q.limit < 1 || q.limit > 5000) return fail(Code::kInvalidArgument, "limit must be 1 to 5,000", "limit");
  std::vector<GKey> chain;
  for (size_t i = 0; i < q.group_by.size(); ++i) {
    const auto g = parse_gkey(q.group_by[i]);
    const std::string loc = "group_by/" + std::to_string(i);
    if (!g) return fail(Code::kInvalidArgument, "unknown group key \"" + q.group_by[i] + "\"", loc);
    if (holdem && (needs_board(*g) || *g == GKey::kIsoBoard))
      return fail(Code::kUnsupported, "hold'em hands have no PLO categories", loc);
    chain.push_back(*g);
  }
  const GKey g0 = chain.empty() ? GKey::kHand : chain.front();
  SortSpec ss;
  {
    const std::string& s = q.sort_key;
    auto action_index = [&](std::string_view prefix) -> std::optional<size_t> {
      const auto x = parse_u64(std::string_view(s).substr(prefix.size()));
      if (!x || *x >= na) return std::nullopt;
      return size_t(*x);
    };
    if (s == "label")
      ss.k = SortSpec::K::kLabel;
    else if (s == "hands")
      ss.k = SortSpec::K::kHands;
    else if (s == "combos")
      ss.k = SortSpec::K::kCombos;
    else if (s == "reach")
      ss.k = SortSpec::K::kReach;
    else if (s == "ev")
      ss.k = SortSpec::K::kEv;
    else if (s == "equity")
      ss.k = SortSpec::K::kEquity;
    else if (s == "eqr")
      ss.k = SortSpec::K::kEqr;
    else if (s.starts_with("freq:") && action_index("freq:"))
      ss.k = SortSpec::K::kFreq, ss.action = *action_index("freq:");
    else if (s.starts_with("action_ev:") && action_index("action_ev:"))
      ss.k = SortSpec::K::kActionEv, ss.action = *action_index("action_ev:");
    else
      return fail(Code::kInvalidArgument, "unknown sort key \"" + s + "\"", "sort_key");
  }
  // within: "g:v/g:v".
  std::vector<std::pair<GKey, uint64_t>> within;
  if (!q.within.empty()) {
    size_t start = 0;
    while (start <= q.within.size()) {
      const size_t slash = q.within.find('/', start);
      const std::string_view part = std::string_view(q.within).substr(
          start, slash == std::string::npos ? std::string::npos : slash - start);
      const size_t colon = part.find(':');
      const auto g = colon == std::string_view::npos ? std::nullopt : parse_gkey(part.substr(0, colon));
      const auto o = g ? parse_value(*g, part.substr(colon + 1)) : std::nullopt;
      if (!o || (holdem && (needs_board(*g) || *g == GKey::kIsoBoard)))
        return fail(Code::kInvalidArgument, "malformed row key \"" + std::string(part) + "\"", "within");
      within.emplace_back(*g, *o);
      if (slash == std::string::npos) break;
      start = slash + 1;
    }
  }

  // ---- Filter ----
  CompiledFilter filter;
  try {
    filter = compile_filter(q.filter, k);
  } catch (const FilterError& e) {
    return fail(Code::kParseError, e.d.message, std::to_string(e.d.offset));
  }
  if (holdem && (filter.reads & 1u))
    return fail(Code::kUnsupported, "hold'em hands have no PLO categories", "filter");
  // A value term on a node without those values would select nothing (and its negation everything): refuse.
  if ((filter.reads & 2u) && v.equity.empty())
    return fail(Code::kUnsupported, "equity is not available at this node (eq filter)", "filter");
  if ((filter.reads & 4u) && (v.ev.empty() || !(v.pot > 0)))
    return fail(Code::kUnsupported, "EV is not available at this node (ev filter)", "filter");

  // ---- Facts ----
  const uint64_t lk = list_key(v);
  Facts f;
  f.hs = &hs;
  bool want_list = false, want_board = (filter.reads & 1u) != 0, want_iso = false;
  auto note = [&](GKey g) {
    want_list |= needs_list(g);
    want_board |= needs_board(g);
    want_iso |= g == GKey::kIsoBoard;
  };
  note(g0);
  for (const auto& w : within) note(w.first);
  if (want_list) f.list = list_facts(cache, hs, lk);
  if (want_board) f.board = board_facts(cache, hs, lk, v.board);
  if (want_iso) f.iso_board = board_iso(cache, hs, lk, v.board);

  // ---- Selection: present, filter, within ----
  const CardMask bm = board_mask(v.board);
  std::shared_ptr<const Bits> fbits;
  if (filter.root) {
    const bool value_free = (filter.reads & 6u) == 0;
    const std::string fkey =
        "F|" + std::to_string(k) + "|" + hex(lk) + "|" + hex(bm) + "|" + filter.normalized;
    if (value_free) {
      if (auto e = cache.find(fkey)) fbits = std::static_pointer_cast<const Bits>(e);
    }
    if (!fbits) {
      HandFacts hf;
      hf.board = f.board.get();
      hf.equity = v.equity, hf.ev = v.ev, hf.pot = v.pot;
      for (const Pl2Term& t : filter.pl2) hf.pl2.push_back(pl2_bits(cache, hs, lk, t));
      auto b = std::make_shared<Bits>(n);
      for (size_t i = 0; i < n; ++i)
        if (!(hs.masks[i] & bm) && eval(*filter.root, hf, i)) b->set(i);
      fbits = value_free ? std::static_pointer_cast<const Bits>(cache.insert(fkey, b)) : b;
    }
  }
  std::vector<uint32_t> sel;
  sel.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    if ((hs.masks[i] & bm) || !(v.reach[i] > 0) || !(hs.weights[i] > 0)) continue;
    if (fbits && !fbits->get(i)) continue;
    bool ok = true;
    for (const auto& [g, o] : within)
      if (f.ordinal(g, i) != o) {
        ok = false;
        break;
      }
    if (ok) sel.push_back(uint32_t(i));
  }
  if (!within.empty() && sel.empty())
    return fail(Code::kNotFound, "group no longer present: \"" + q.within + "\"", "within");

  // ---- Aggregate ----
  const uint32_t fields = q.fields;
  auto want = [&](HandTableField f) { return (fields & uint32_t(f)) != 0; };
  Inputs in;
  in.v = &v;
  in.n = n;
  in.na = na;
  in.strat = !v.strategy.empty() && na > 0;
  in.ev = !v.ev.empty();
  in.eq = !v.equity.empty();
  in.aev = in.strat && !v.action_ev.empty();
  const bool eqr = want(HandTableField::kEqr) || ss.k == SortSpec::K::kEqr;
  in.need_freq = in.strat && (want(HandTableField::kFreq) || ss.k == SortSpec::K::kFreq);
  in.need_aev = in.aev && (want(HandTableField::kActionEv) || ss.k == SortSpec::K::kActionEv);
  in.need_ev = in.ev && (want(HandTableField::kEv) || ss.k == SortSpec::K::kEv || (eqr && in.eq));
  in.need_eq = in.eq && (want(HandTableField::kEquity) || ss.k == SortSpec::K::kEquity || (eqr && in.ev));
  const bool per_hand = chain.empty() || g0 == GKey::kHand;
  const bool label_sort = ss.k == SortSpec::K::kLabel;
  Rows rows(in), tot(in);  // rows: only order / rep for grouped levels (pl6.md §3.2)
  std::vector<Item> items;
  std::vector<uint32_t> member, member_start;  // grouped: the hands of row r are member[member_start[r] ..]
  if (per_hand) {
    // One row per hand: sort keys straight from the hand arrays; rows are built for the page only.
    tot.add_row(0, sel.empty() ? 0 : sel.front());
    items.reserve(sel.size());
    for (const uint32_t i : sel) {
      add(tot, 0, in, i);
      items.push_back({label_sort ? 0.0 : hand_value(ss, in, i, v.pot), hs.ids[i], i});
    }
  } else {
    uint64_t d = domain(g0, k);
    if (g0 == GKey::kIsoBoard) d = f.iso_board->index.size();
    // Number the rows (first appearance); accumulate only what the sort key needs; the page's rows are
    // aggregated afterwards from their hands (in the same order, so their values equal the sort keys
    // exactly).
    std::vector<int32_t> slot(d, -1);
    std::vector<uint32_t> row_of(sel.size());
    std::vector<uint64_t> order;
    std::vector<uint32_t> rep;
    for (size_t j = 0; j < sel.size(); ++j) {
      const uint32_t i = sel[j];
      const uint64_t sl = g0 == GKey::kIsoBoard ? f.iso_board->group[i] : f.ordinal(g0, i);
      int32_t& s = slot[sl];
      if (s < 0) s = int32_t(order.size()), order.push_back(f.ordinal(g0, i)), rep.push_back(i);
      row_of[j] = uint32_t(s);
    }
    const size_t R = order.size();
    if (R <= kFullRows) {
      // Few rows: every column, one pass; totals are the sum of the rows.
      rows.init(std::move(order), std::move(rep));
      for (size_t j = 0; j < sel.size(); ++j) add(rows, row_of[j], in, sel[j]);
      sum_rows(rows, tot);
      items.reserve(R);
      for (uint32_t r = 0; r < R; ++r)
        items.push_back({label_sort ? 0.0 : sort_value(ss, rows, r, in, v.pot), rows.order[r], r});
    } else {
      tot.add_row(0, sel.empty() ? 0 : sel.front());
      for (const uint32_t i : sel) add(tot, 0, in, i);
      std::vector<double> ka, kb, kc;
      std::vector<uint32_t> cnt(R, 0);
      using SK = SortSpec::K;
      const bool two = ss.k == SK::kFreq || ss.k == SK::kEv || ss.k == SK::kEquity || ss.k == SK::kActionEv ||
                       ss.k == SK::kEqr;
      if (ss.k != SK::kLabel && ss.k != SK::kHands) ka.assign(R, 0.0);
      if (two) kb.assign(R, 0.0);
      if (ss.k == SK::kEqr) kc.assign(R, 0.0);
      for (size_t j = 0; j < sel.size(); ++j) {
        const uint32_t i = sel[j], r = row_of[j];
        ++cnt[r];
        const double re = v.reach[i];
        const double w = v.matchups.empty() ? re : re * double(v.matchups[i]);
        switch (ss.k) {
          case SK::kLabel:
          case SK::kHands:
            break;
          case SK::kCombos:
            ka[r] += hs.weights[i];
            break;
          case SK::kReach:
            ka[r] += re;
            break;
          case SK::kFreq:
            if (in.need_freq) ka[r] += re * double(v.strategy[ss.action * n + i]);
            kb[r] += re;
            break;
          case SK::kEv:
            if (in.need_ev) ka[r] += w * double(v.ev[i]);
            kb[r] += w;
            break;
          case SK::kEquity:
            if (in.need_eq) ka[r] += w * double(v.equity[i]);
            kb[r] += w;
            break;
          case SK::kActionEv:
            if (in.need_aev) {
              const double sa = v.strategy[ss.action * n + i];
              kb[r] += w * sa;
              ka[r] += w * sa * double(v.action_ev[ss.action * n + i]);
            }
            break;
          case SK::kEqr:
            if (in.need_ev) ka[r] += w * double(v.ev[i]);
            if (in.need_eq) kc[r] += w * double(v.equity[i]);
            kb[r] += w;
            break;
        }
      }
      items.reserve(R);
      for (uint32_t r = 0; r < R; ++r) {
        double val = 0;
        switch (ss.k) {
          case SK::kLabel:
            break;
          case SK::kHands:
            val = cnt[r];
            break;
          case SK::kCombos:
          case SK::kReach:
            val = ka[r];
            break;
          case SK::kFreq:
          case SK::kEv:
          case SK::kEquity:
          case SK::kActionEv:
            val = kb[r] > 0 ? ka[r] / kb[r] : 0;
            break;
          case SK::kEqr: {
            const double ev = in.need_ev && kb[r] > 0 ? ka[r] / kb[r] : 0,
                         eq = in.need_eq && kb[r] > 0 ? kc[r] / kb[r] : 0;
            val = eq > 0 && v.pot > 0 ? ev / (eq * v.pot) : 0;
            break;
          }
        }
        items.push_back({val, order[r], r});
      }
      // Hands of each row, in selection order (CSR), for the page rows.
      std::vector<uint32_t> start(R + 1, 0);
      for (uint32_t r = 0; r < R; ++r) start[r + 1] = start[r] + cnt[r];
      member.resize(sel.size());
      std::vector<uint32_t> fill(start.begin(), start.end() - 1);
      for (size_t j = 0; j < sel.size(); ++j) member[fill[row_of[j]]++] = sel[j];
      member_start = std::move(start);
      rows.order = std::move(order);
      rows.rep = std::move(rep);
    }
  }

  // ---- Sort and page ----
  const size_t begin = std::min<size_t>(q.offset, items.size());
  const size_t end = std::min<size_t>(size_t(q.offset) + q.limit, items.size());
  select_page(items, begin, end, label_sort, q.descending);

  HandTablePage page;
  page.total_rows = items.size();
  page.space = {std::string(variant_name(v.variant)), k, binom52(kNumCards, k), "colex"};
  if (in.strat) page.actions = v.actions;
  uint32_t avail = 0;
  if (in.strat) avail |= uint32_t(HandTableField::kFreq);
  if (in.ev) avail |= uint32_t(HandTableField::kEv);
  if (in.aev) avail |= uint32_t(HandTableField::kActionEv);
  if (in.eq) avail |= uint32_t(HandTableField::kEquity);
  if (in.ev && in.eq) avail |= uint32_t(HandTableField::kEqr);
  page.available = avail & fields;
  page.totals = finish(tot, 0, in, fields, v.pot);
  page.totals.key = q.within;
  page.totals.label = "All";
  const std::string prefix = q.within.empty() ? "" : q.within + "/";
  const std::string gname(kKeyNames[size_t(g0)]);
  const bool leaf = per_hand;
  page.rows.reserve(end - begin);
  Rows one(in);
  for (size_t j = begin; j < end; ++j) {
    HandTableRow r;
    uint32_t rep;
    if (per_hand) {
      rep = items[j].r;
      const uint32_t x = one.add_row(hs.ids[rep], rep);
      add(one, x, in, rep);
      r = finish(one, x, in, fields, v.pot);
    } else if (member_start.empty()) {
      rep = rows.rep[items[j].r];
      r = finish(rows, items[j].r, in, fields, v.pot);
    } else {
      const uint32_t g = items[j].r;
      rep = rows.rep[g];
      const uint32_t x = one.add_row(rows.order[g], rep);
      for (uint32_t m = member_start[g]; m < member_start[g + 1]; ++m) add(one, x, in, member[m]);
      r = finish(one, x, in, fields, v.pot);
    }
    r.key = prefix + gname + ":" + value_text(g0, r.order);
    r.label = label_of(g0, r.order, hs.cards[rep]);
    r.leaf = leaf;
    page.rows.push_back(std::move(r));
  }
  return page;
}

}  // namespace

api::HandTablePage query_hands(const HandQueryView& view, const api::HandTableQuery& q,
                               HandQueryCache& cache) noexcept {
  try {
    return run_query(view, q, cache);
  } catch (const std::bad_alloc&) {
    return fail(Code::kOutOfMemory, "out of memory", "");
  } catch (const std::exception& e) {
    return fail(Code::kInternal, e.what(), "");
  }
}

api::HandFilterCheck check_hand_filter(int cards, const std::string& text) {
  api::HandFilterCheck out;
  try {
    CompiledFilter f = compile_filter(text, cards);
    out.whole_pl2 = f.whole_pl2;
    out.normalized = f.normalized;
    out.reads = f.reads;
    for (const auto& w : f.warnings)
      out.diagnostics.push_back({int32_t(w.severity), int32_t(w.offset), int32_t(w.length), w.message});
  } catch (const FilterError& e) {
    out.status = {Code::kParseError, e.d.message, std::to_string(e.d.offset)};
    out.diagnostics.push_back({2, int32_t(e.d.offset), int32_t(e.d.length), e.d.message});
  }
  return out;
}

// ================================================================================================================
// OmahaSolver adapter (pl6.md §3.3)
// ================================================================================================================

HandQueryView OmahaQueryData::view(int seat) const {
  HandQueryView v;
  v.variant = variant;
  v.board = board;
  v.hands = hands[seat];
  v.reach = reach[seat];
  v.matchups = matchups[seat];
  if (seat == actor) {
    v.actions = actions;
    v.strategy = strategy;
  }
  v.ev = ev[seat];
  v.equity = equity[seat];
  v.pot = pot;
  return v;
}

OmahaQueryData omaha_query_data(OmahaSolver& s, NodeRef at, const OmahaQueryOptions& opts) {
  const ActionTree& tree = s.tree();
  if (at.node >= tree.size()) throw std::invalid_argument("omaha_query_data: no such node");
  const TreeNode& node = tree.node(at.node);
  if (node.kind == NodeKind::kChance)
    throw std::invalid_argument("omaha_query_data: a chance node has no hands to show");
  const Street st = node.street;
  if (at.board < 0 || at.board >= s.num_boards(st))
    throw std::invalid_argument("omaha_query_data: no such board");

  OmahaQueryData d;
  d.variant = s.variant();
  // Board instance per street along the way up.
  std::array<int, kNumStreets> bidx{};
  bidx.fill(-1);
  for (int si = street_index(st), b = at.board; si >= 0 && b >= 0; --si) {
    bidx[size_t(si)] = b;
    b = s.board(Street(si), b).parent;
  }
  const BoardInstance& bi = s.board(st, at.board);
  d.board.assign(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
  const CardMask bm = board_mask(d.board);
  for (int p = 0; p < 2; ++p) {
    d.hands[p] = &s.hands(p);
    d.reach[p] = s.hands(p).weights;
    for (int i = 0; i < s.hands(p).size(); ++i)
      if (s.hands(p).masks[size_t(i)] & bm) d.reach[p][size_t(i)] = 0;
  }
  // Own strategy products along the path.
  uint32_t cur = at.node;
  while (tree.node(cur).parent >= 0) {
    const uint32_t par = uint32_t(tree.node(cur).parent);
    const TreeNode& pn = tree.node(par);
    if (pn.kind == NodeKind::kDecision) {
      const auto ch = tree.children(par);
      const size_t a = size_t(std::find(ch.begin(), ch.end(), cur) - ch.begin());
      const int b = bidx[size_t(street_index(pn.street))];
      const std::vector<float> strat = s.average_strategy(NodeRef{par, b});
      const int p = pn.player;
      const size_t n = d.reach[p].size();
      for (size_t i = 0; i < n; ++i) d.reach[p][i] *= strat[a * n + i];
    }
    cur = par;
  }
  // Matchups and river equity through the terminal kernels (payoff 1).
  SubsetIndex ix(s.hands(0), s.hands(1));
  TerminalScratch scratch;
  std::unique_ptr<OmahaRiverRanks> ranks;
  if (opts.equity && d.board.size() == 5) {
    std::array<Card, 5> b5{};
    std::copy(d.board.begin(), d.board.end(), b5.begin());
    ranks = std::make_unique<OmahaRiverRanks>(variant_info(d.variant).exactly_two, s.hands(0), s.hands(1),
                                              std::vector<std::array<Card, 5>>{b5});
  }
  for (int p = 0; p < 2; ++p) {
    const size_t n = d.reach[p].size();
    d.matchups[p].assign(n, 0.f);
    k_fold(ix, s.hands(p), s.hands(1 - p), p, bm, d.reach[1 - p].data(), 1.0, d.matchups[p].data(), scratch);
    if (ranks) {
      std::vector<float> wl(n, 0.f);
      k_showdown(ix, *ranks, p, 0, d.reach[1 - p].data(), 1.0, 0.0, wl.data(), scratch);
      d.equity[p].assign(n, 0.f);
      for (size_t i = 0; i < n; ++i) {
        const double all = d.matchups[p][i];
        d.equity[p][i] = all > 0 ? float((double(wl[i]) + all) / (2 * all)) : 0.f;
      }
    }
  }
  if (opts.root_ev && at.node == 0 && at.board == 0) {
    const OmahaRootValues rv = s.root_values();
    d.ev[0] = rv.ev[0], d.ev[1] = rv.ev[1];
  }
  d.pot = tree.pot(at.node);
  if (node.kind == NodeKind::kDecision) {
    d.actor = node.player;
    for (int a = 0; a < node.num_children; ++a) d.actions.push_back(to_string(tree.action(at.node, a)));
    d.strategy = s.average_strategy(at);
  }
  return d;
}

}  // namespace gs

// ================================================================================================================
// gs::api entry points
// ================================================================================================================

namespace gs::api {

HandFilterCheck check_hand_filter(const std::string& variant, const std::string& text) noexcept {
  try {
    const auto v = gs::parse_variant(variant);
    if (!v || *v == gs::Variant::kNlhe) {
      HandFilterCheck out;
      out.status = {Code::kInvalidArgument,
                    v ? "hold'em filters use the hold'em grammar" : "unknown variant \"" + variant + "\"",
                    "variant"};
      return out;
    }
    return gs::check_hand_filter(gs::hole_cards(*v), text);
  } catch (const std::exception& e) {
    HandFilterCheck out;
    out.status = {Code::kInternal, e.what(), ""};
    return out;
  }
}

StringVec hand_group_keys() noexcept {
  try {
    StringVec out;
    for (const auto k : gs::kKeyNames) out.emplace_back(k);
    return out;
  } catch (...) {
    return {};
  }
}

}  // namespace gs::api
