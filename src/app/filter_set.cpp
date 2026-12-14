#include "app/filter_set.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <functional>

#include "app/hand_math.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

using gs::api::CategoryDefs;

const CategoryDefs& defs() {
  static const CategoryDefs d = gs::api::category_defs();
  return d;
}

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

std::string pct_text(double v) {
  if (std::abs(v - std::round(v)) < 1e-9) return std::to_string(int64_t(std::llround(v)));
  std::string s = std::to_string(v);
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s;
}

std::optional<double> parse_number(std::string_view s) {
  if (s.empty()) return std::nullopt;
  double v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
  return v;
}

// "75-", "50-75", "-25" -> {lo, hi} (open ends are nullopt).
std::optional<std::pair<std::optional<double>, std::optional<double>>> parse_bounds(std::string_view s) {
  const size_t dash = s.find('-', 1);
  const size_t at = s.starts_with("-") ? 0 : dash;
  if (at == std::string_view::npos) return std::nullopt;
  const std::string_view a = s.substr(0, at), b = s.substr(at + 1);
  std::optional<double> lo, hi;
  if (!a.empty()) {
    lo = parse_number(a);
    if (!lo) return std::nullopt;
  }
  if (!b.empty()) {
    hi = parse_number(b);
    if (!hi) return std::nullopt;
  }
  if (!lo && !hi) return std::nullopt;
  return std::make_pair(lo, hi);
}

int made_id(std::string_view key) {
  for (const auto& d : defs().made)
    if (d.key == key) return d.id;
  return -1;
}
int flag_bit(std::string_view key) {
  for (const auto& d : defs().draw_flags)
    if (d.key == key) return d.id;
  return -1;
}
int draw_row_id(std::string_view key) {
  for (const auto& d : draw_rows())
    if (d.key == key) return int(d.row);
  return -1;
}

}  // namespace

// ---- Draw rows ------------------------------------------------------------------------------------------------

const std::vector<DrawRowDef>& draw_rows() {
  static const std::vector<DrawRowDef> rows = {
      {DrawRow::kComboDraw, "combo_draw", "Combo draw"},
      {DrawRow::kNutFlushDraw, "nut_flush_draw", "Nut flush draw"},
      {DrawRow::kFlushDraw, "flush_draw", "Flush draw"},
      {DrawRow::k8Out, "8out_straight_draw", "Open-ended"},
      {DrawRow::k4Out, "4out_straight_draw", "Gutshot"},
      {DrawRow::kBdfd2, "bdfd_2card", "Backdoor flush (2 cards)"},
      {DrawRow::kBdfd1, "bdfd_1card", "Backdoor flush (1 card)"},
      {DrawRow::kBackdoorStraight, "backdoor_straight", "Backdoor straight"},
      {DrawRow::kOvercards, "overcards", "Overcards"},
      {DrawRow::kNoDraw, "no_draw", "No draw"},
  };
  return rows;
}

DrawRow draw_row_of(uint16_t flags, int combo) {
  using gs::api::DrawClass;
  switch (DrawClass(gs::api::draw_class_of(flags))) {
    case DrawClass::kComboDraw:
      return DrawRow::kComboDraw;
    case DrawClass::kNutFlushDraw:
      return DrawRow::kNutFlushDraw;
    case DrawClass::kFlushDraw:
      return DrawRow::kFlushDraw;
    case DrawClass::k8OutStraight:
      return DrawRow::k8Out;
    case DrawClass::k4OutStraight:
      return DrawRow::k4Out;
    case DrawClass::kBackdoor: {
      if (!(flags & gs::api::kDrawBackdoorFlush)) return DrawRow::kBackdoorStraight;
      // A backdoor flush draw needs three more of a suit with the board: both hole cards of it (2 cards)
      // with one on the board, or one hole card with two on the board (1 card).
      const ComboCards cc = combo_table()[size_t(combo)];
      return card_suit(cc.lo) == card_suit(cc.hi) ? DrawRow::kBdfd2 : DrawRow::kBdfd1;
    }
    case DrawClass::kOvercards:
      return DrawRow::kOvercards;
    case DrawClass::kNoDraw:
      break;
  }
  return DrawRow::kNoDraw;
}

// ---- State ------------------------------------------------------------------------------------------------------

bool FilterSet::empty() const {
  if (!picks.empty() || !trim(typed).empty() || !trim(hand_expr).empty() || suit_classes != 0) return false;
  for (const uint8_t s : suits)
    if (s != 0 && s != 0xF) return false;
  return true;
}

std::string_view row_group(std::string_view row_id) {
  const size_t c = row_id.find(':');
  return c == std::string_view::npos ? std::string_view{} : row_id.substr(0, c);
}

std::string row_term(std::string_view id) {
  const std::string_view g = row_group(id);
  const std::string_view v = g.empty() ? std::string_view{} : id.substr(g.size() + 1);
  if (v.empty()) return "";
  if (g == "made") return made_id(v) >= 0 ? std::string(v) : "";
  if (g == "draw") return draw_row_id(v) >= 0 ? std::string(v) : "";
  if (g == "custom") return "\"" + std::string(v) + "\"";
  if (g == "eq" || g == "ev") {
    const auto b = parse_bounds(v);
    if (!b) return "";
    const std::string n(g);
    if (b->first && b->second) return n + " >= " + pct_text(*b->first) + " && " + n + " < " + pct_text(*b->second);
    if (b->first) return n + " >= " + pct_text(*b->first);
    return n + " < " + pct_text(*b->second);
  }
  return "";
}

std::string picks_expression(const std::vector<RowPick>& picks) {
  static constexpr std::string_view kGroups[] = {"made", "draw", "eq", "ev", "custom"};
  // The explorer's order inside a group: made strongest first, draw rows as listed, buckets high to low,
  // custom groups in click order.
  auto key = [](const RowPick& p) -> double {
    const std::string_view g = row_group(p.row), v = std::string_view(p.row).substr(g.size() + 1);
    if (g == "made") return -double(made_id(v));
    if (g == "draw") {
      const auto& rows = draw_rows();
      for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].key == v) return double(i);
      return 1e9;
    }
    if (g == "eq" || g == "ev") {
      const auto b = parse_bounds(v);
      return b && b->first ? -*b->first : 1e9;
    }
    return 0;
  };
  std::string out;
  for (const std::string_view g : kGroups) {
    std::vector<RowPick> in;
    for (const auto& p : picks)
      if (row_group(p.row) == g && !row_term(p.row).empty()) in.push_back(p);
    std::stable_sort(in.begin(), in.end(), [&](const RowPick& a, const RowPick& b) { return key(a) < key(b); });
    std::string pos, neg;
    int npos = 0;
    for (const auto& p : in) {
      const std::string t = row_term(p.row);
      const bool compound = t.find(' ') != std::string::npos;
      if (p.negated) {
        neg += (neg.empty() ? "" : " && ") + std::string("!") + (compound ? "(" + t + ")" : t);
      } else {
        pos += (pos.empty() ? "" : " || ") + (t.find("&&") != std::string::npos ? "(" + t + ")" : t);
        ++npos;
      }
    }
    if (npos == 1 && pos.starts_with("(")) pos = pos.substr(1, pos.size() - 2);  // "(eq >= 50 && eq < 75)"
    for (const std::string& c : {pos, neg})
      if (!c.empty()) out += (out.empty() ? "" : " && ") + ("(" + c + ")");
  }
  return out;
}

std::string filter_expression(const FilterSet& f) { return f.picks.empty() ? trim(f.typed) : picks_expression(f.picks); }

FilterSet toggled_pick(const FilterSet& f, std::string_view row_id, bool negated) {
  FilterSet out = f;
  out.typed.clear();
  const auto it = std::find_if(out.picks.begin(), out.picks.end(), [&](const RowPick& p) { return p.row == row_id; });
  if (it == out.picks.end()) {
    out.picks.push_back({std::string(row_id), negated});
  } else if (it->negated == negated) {
    out.picks.erase(it);
  } else {
    it->negated = negated;
  }
  return out;
}

FilterSet toggled_suit(const FilterSet& f, int row, int suit, bool additive, int rows) {
  FilterSet out = f;
  if (row < 0 || row >= rows || suit < 0 || suit > 3) return out;
  out.suits.resize(size_t(std::max<int>(rows, int(out.suits.size()))), 0);
  uint8_t& m = out.suits[size_t(row)];
  const uint8_t bit = uint8_t(1u << suit);
  if (!additive) {
    m = m == bit ? 0 : bit;
  } else {
    m = m == 0 ? bit : uint8_t(m ^ bit);
    if (m == 0xF) m = 0;
  }
  while (!out.suits.empty() && out.suits.back() == 0) out.suits.pop_back();
  return out;
}

FilterSet with_typed(const FilterSet& f, std::string text) {
  FilterSet out = f;
  out.picks.clear();
  out.typed = std::move(text);
  return out;
}

// ---- Parser -------------------------------------------------------------------------------------------------------

namespace {

struct Token {
  enum class T : uint8_t { kEnd, kLParen, kRParen, kNot, kAnd, kOr, kCmp, kWord, kQuoted, kBad };
  T t = T::kEnd;
  std::string text;
  int pos = 0;
};

bool word_char(char c) {
  return !std::isspace(static_cast<unsigned char>(c)) && c != '(' && c != ')' && c != '!' && c != '&' &&
         c != '|' && c != '<' && c != '>' && c != '=' && c != '"';
}

std::vector<Token> tokenize(std::string_view s) {
  std::vector<Token> out;
  size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    Token t;
    t.pos = int(i);
    if (c == '(') {
      t.t = Token::T::kLParen, ++i;
    } else if (c == ')') {
      t.t = Token::T::kRParen, ++i;
    } else if (c == '!' && !(i + 1 < s.size() && s[i + 1] == '=')) {
      t.t = Token::T::kNot, ++i;
    } else if (c == '&') {
      t.t = Token::T::kAnd;
      i += i + 1 < s.size() && s[i + 1] == '&' ? 2 : 1;
    } else if (c == '|') {
      t.t = Token::T::kOr;
      i += i + 1 < s.size() && s[i + 1] == '|' ? 2 : 1;
    } else if (c == '<' || c == '>' || c == '=') {
      t.t = Token::T::kCmp;
      t.text = std::string(1, c);
      ++i;
      if (i < s.size() && s[i] == '=') t.text += '=', ++i;
    } else if (c == '"') {
      const size_t end = s.find('"', i + 1);
      if (end == std::string_view::npos) {
        t.t = Token::T::kBad;
        t.text = "missing closing quote";
        i = s.size();
      } else {
        t.t = Token::T::kQuoted;
        t.text = std::string(s.substr(i + 1, end - i - 1));
        i = end + 1;
      }
    } else if (word_char(c)) {
      size_t j = i;
      while (j < s.size() && word_char(s[j])) ++j;
      t.t = Token::T::kWord;
      t.text = std::string(s.substr(i, j - i));
      i = j;
    } else {
      t.t = Token::T::kBad;
      t.text = std::string("unexpected '") + c + "'";
      ++i;
    }
    out.push_back(std::move(t));
  }
  Token e;
  e.pos = int(s.size());
  out.push_back(e);
  return out;
}

FilterNode term_node(FilterTerm t) {
  FilterNode n;
  n.op = FilterNode::Op::kTerm;
  n.term = std::move(t);
  return n;
}

// Upper case only: a lower-case letter is the start of a name ("t" while typing "top_pair").
int rank_of_char(char c) {
  static constexpr std::string_view kRanks = "23456789TJQKA";
  const size_t p = kRanks.find(c);
  return p == std::string_view::npos ? -1 : int(p);
}

struct Parser {
  Parser(const CustomGroups& c, std::vector<std::string>& st, std::vector<Token> t)
      : custom(c), stack(st), toks(std::move(t)) {}
  const CustomGroups& custom;
  std::vector<std::string>& stack;  // custom groups being expanded (cycle check)
  std::vector<Token> toks;
  size_t at = 0;
  std::string error;
  int error_pos = -1;
  uint32_t fields = 0;

  const Token& peek() const { return toks[at]; }
  bool fail(const std::string& msg, int pos) {
    if (error.empty()) error = msg, error_pos = pos;
    return false;
  }

  std::optional<FilterNode> expr() {
    auto left = conj();
    if (!left) return std::nullopt;
    if (peek().t != Token::T::kOr) return left;
    FilterNode n;
    n.op = FilterNode::Op::kOr;
    n.kids.push_back(std::move(*left));
    while (peek().t == Token::T::kOr) {
      ++at;
      auto r = conj();
      if (!r) return std::nullopt;
      n.kids.push_back(std::move(*r));
    }
    return n;
  }
  std::optional<FilterNode> conj() {
    auto left = unary();
    if (!left) return std::nullopt;
    if (peek().t != Token::T::kAnd) return left;
    FilterNode n;
    n.op = FilterNode::Op::kAnd;
    n.kids.push_back(std::move(*left));
    while (peek().t == Token::T::kAnd) {
      ++at;
      auto r = unary();
      if (!r) return std::nullopt;
      n.kids.push_back(std::move(*r));
    }
    return n;
  }
  std::optional<FilterNode> unary() {
    const Token& t = peek();
    if (t.t == Token::T::kNot) {
      ++at;
      auto k = unary();
      if (!k) return std::nullopt;
      FilterNode n;
      n.op = FilterNode::Op::kNot;
      n.kids.push_back(std::move(*k));
      return n;
    }
    if (t.t == Token::T::kLParen) {
      ++at;
      auto e = expr();
      if (!e) return std::nullopt;
      if (peek().t != Token::T::kRParen) {
        fail("expected ')'", peek().pos);
        return std::nullopt;
      }
      ++at;
      return e;
    }
    return term();
  }
  std::optional<FilterNode> group(const CustomGroup& g, int pos) {
    if (std::find(stack.begin(), stack.end(), g.name) != stack.end()) {
      fail("custom group \"" + g.name + "\" refers to itself", pos);
      return std::nullopt;
    }
    stack.push_back(g.name);
    Parser sub(custom, stack, tokenize(g.expression));
    std::optional<FilterNode> e;
    if (sub.peek().t == Token::T::kEnd) {
      sub.fail("is empty", 0);
    } else {
      e = sub.expr();
      if (e && sub.peek().t != Token::T::kEnd) e.reset(), sub.fail("unexpected '" + sub.peek().text + "'", sub.peek().pos);
    }
    stack.pop_back();
    if (!e) {
      fail("custom group \"" + g.name + "\": " + sub.error, pos);
      return std::nullopt;
    }
    fields |= sub.fields;
    return e;
  }
  const CustomGroup* find_group(std::string_view name) const {
    for (const auto& g : custom)
      if (g.name == name) return &g;
    return nullptr;
  }
  std::optional<FilterNode> term() {
    const Token t = peek();
    using K = FilterTerm::Kind;
    if (t.t == Token::T::kQuoted) {
      ++at;
      if (const CustomGroup* g = find_group(t.text)) return group(*g, t.pos);
      fail("no custom group named \"" + t.text + "\"", t.pos);
      return std::nullopt;
    }
    if (t.t == Token::T::kBad) {
      fail(t.text, t.pos);
      return std::nullopt;
    }
    if (t.t != Token::T::kWord) {
      fail(t.t == Token::T::kEnd ? "expected a term" : "unexpected '" + (t.text.empty() ? std::string(t.t == Token::T::kRParen ? ")" : t.t == Token::T::kAnd ? "&&" : "||") : t.text) + "'",
           t.pos);
      return std::nullopt;
    }
    ++at;
    const std::string& w = t.text;
    // eq / ev comparisons ("eq > 75", "ev <= 25").
    if ((w == "eq" || w == "ev") && peek().t == Token::T::kCmp) {
      const Token op = peek();
      ++at;
      const Token num = peek();
      const auto v = num.t == Token::T::kWord ? parse_number(num.text) : std::nullopt;
      if (!v) {
        fail("expected a number after '" + w + " " + op.text + "'", num.pos);
        return std::nullopt;
      }
      ++at;
      FilterTerm ft;
      ft.kind = w == "eq" ? K::kEquity : K::kEv;
      fields |= w == "eq" ? uint32_t(gs::api::kEquity) : uint32_t(gs::api::kValues);
      if (op.text == ">") ft.lo = *v, ft.lo_incl = false;
      else if (op.text == ">=") ft.lo = *v, ft.lo_incl = true;
      else if (op.text == "<") ft.hi = *v, ft.hi_incl = false;
      else if (op.text == "<=") ft.hi = *v, ft.hi_incl = true;
      else {
        fail("use <, <=, > or >= after '" + w + "'", op.pos);
        return std::nullopt;
      }
      return term_node(ft);
    }
    // Prefixed keys.
    auto prefixed = [&](std::string_view p) { return w.size() > p.size() && std::string_view(w).starts_with(p); };
    FilterTerm ft;
    if (prefixed("made:")) {
      const int id = made_id(std::string_view(w).substr(5));
      if (id < 0) return fail("unknown made category '" + w.substr(5) + "'", t.pos + 5), std::nullopt;
      ft.kind = K::kMade, ft.id = id;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (prefixed("draw:")) {
      const std::string_view k = std::string_view(w).substr(5);
      if (k == "backdoor_draw") {
        ft.kind = K::kBackdoorAny;
      } else {
        const int id = draw_row_id(k);
        if (id < 0) return fail("unknown draw '" + std::string(k) + "'", t.pos + 5), std::nullopt;
        ft.kind = K::kDraw, ft.id = id;
      }
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (prefixed("flag:")) {
      const int bit = flag_bit(std::string_view(w).substr(5));
      if (bit < 0) return fail("unknown draw flag '" + w.substr(5) + "'", t.pos + 5), std::nullopt;
      ft.kind = K::kFlag, ft.id = bit;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    // Bare keys: made -> draw row -> draw flag -> custom group.
    if (const int id = made_id(w); id >= 0) {
      ft.kind = K::kMade, ft.id = id;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (const int id = draw_row_id(w); id >= 0) {
      ft.kind = K::kDraw, ft.id = id;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (w == "backdoor_draw") {
      ft.kind = K::kBackdoorAny;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (const int bit = flag_bit(w); bit >= 0) {
      ft.kind = K::kFlag, ft.id = bit;
      fields |= gs::api::kCategories;
      return term_node(ft);
    }
    if (const CustomGroup* g = find_group(w)) return group(*g, t.pos);
    // A rank: every hand holding it ("A").
    if (w.size() == 1 && rank_of_char(w[0]) >= 0) {
      const int r = rank_of_char(w[0]);
      auto m = std::make_shared<std::vector<uint8_t>>(size_t(kNumCombos), 0);
      for (int c = 0; c < kNumCombos; ++c) {
        const ComboCards cc = combo_table()[size_t(c)];
        (*m)[size_t(c)] = card_rank(cc.lo) == r || card_rank(cc.hi) == r;
      }
      ft.kind = K::kCombos, ft.combos = std::move(m);
      return term_node(ft);
    }
    // Range text ("AKs", "QQ+", "AhKh", "A5s-A2s").
    const gs::api::RangeParse rp = gs::api::parse_range(w);
    if (rp.status.ok() && rp.weights.size() == size_t(kNumCombos) && rp.combos > 0) {
      auto m = std::make_shared<std::vector<uint8_t>>(size_t(kNumCombos), 0);
      for (int c = 0; c < kNumCombos; ++c) (*m)[size_t(c)] = rp.weights[size_t(c)] > 0;
      ft.kind = K::kCombos, ft.combos = std::move(m);
      return term_node(ft);
    }
    fail("unknown name '" + w + "'", t.pos);
    return std::nullopt;
  }
};

bool in_range(const FilterTerm& t, double x) {
  if (t.lo > -1e299 && (t.lo_incl ? x < t.lo : x <= t.lo)) return false;
  if (t.hi < 1e299 && (t.hi_incl ? x > t.hi : x >= t.hi)) return false;
  return true;
}

}  // namespace

FilterParse parse_filter(std::string_view text, const CustomGroups& custom) {
  FilterParse out;
  std::vector<std::string> stack;
  Parser p(custom, stack, tokenize(text));
  if (p.peek().t == Token::T::kEnd) return out;  // empty: no clause
  auto e = p.expr();
  if (e && p.peek().t != Token::T::kEnd) {
    const Token& t = p.peek();
    p.fail(t.t == Token::T::kRParen ? "unmatched ')'" : "expected '&&' or '||'", t.pos);
    e.reset();
  }
  if (!e) {
    out.error = p.error.empty() ? "cannot read the expression" : p.error;
    out.error_pos = p.error_pos;
    return out;
  }
  out.expr = std::move(e);
  out.fields = p.fields;
  return out;
}

// ---- Evaluation ---------------------------------------------------------------------------------------------------

ComboFacts::ComboFacts(const gs::api::NodeView& n, int seat) {
  if (n.made_category.size() == size_t(kNumCombos)) made_ = n.made_category.data();
  if (n.draw_flags.size() == size_t(kNumCombos)) flags_ = n.draw_flags.data();
  eq_ = hand_row(n.equity, seat);
  ev_ = hand_row(n.ev, seat);
  pot_ = double(n.header.pot);
  draw_.assign(size_t(kNumCombos), DrawRow::kNoDraw);
  if (made_)
    for (int c = 0; c < kNumCombos; ++c) draw_[size_t(c)] = draw_row_of(flags(c), c);
}

bool eval_filter(const FilterNode& e, const ComboFacts& f, int c) {
  using O = FilterNode::Op;
  using K = FilterTerm::Kind;
  switch (e.op) {
    case O::kAnd:
      for (const auto& k : e.kids)
        if (!eval_filter(k, f, c)) return false;
      return true;
    case O::kOr:
      for (const auto& k : e.kids)
        if (eval_filter(k, f, c)) return true;
      return false;
    case O::kNot:
      return !e.kids.empty() && !eval_filter(e.kids.front(), f, c);
    case O::kTerm:
      break;
  }
  const FilterTerm& t = e.term;
  const bool cat = f.has_categories() && f.made(c) != gs::api::kNoCategory;
  switch (t.kind) {
    case K::kMade:
      return cat && f.made(c) == t.id;
    case K::kDraw:
      return cat && int(f.draw(c)) == t.id;
    case K::kBackdoorAny: {
      const DrawRow d = f.draw(c);
      return cat && (d == DrawRow::kBdfd1 || d == DrawRow::kBdfd2 || d == DrawRow::kBackdoorStraight);
    }
    case K::kFlag:
      return cat && (f.flags(c) >> t.id & 1);
    case K::kEquity:
      return f.has_equity() && in_range(t, f.equity_pct(c));
    case K::kEv:
      return f.has_ev() && in_range(t, f.ev_pct(c));
    case K::kCombos:
      return t.combos && (*t.combos)[size_t(c)] != 0;
    case K::kTrue:
      return true;
  }
  return false;
}

bool suits_pass(const std::vector<uint8_t>& suits, int c) {
  auto ok = [&](size_t row, int card) { return row >= suits.size() || suits[row] == 0 || (suits[row] >> card_suit(card) & 1); };
  const ComboCards cc = combo_table()[size_t(c)];
  // High card first; a pair (equal ranks) passes when either assignment fits.
  const int hi = card_rank(cc.hi) >= card_rank(cc.lo) ? cc.hi : cc.lo, lo = hi == cc.hi ? cc.lo : cc.hi;
  if (ok(0, hi) && ok(1, lo)) return true;
  return card_rank(hi) == card_rank(lo) && ok(0, lo) && ok(1, hi);
}

HandFilter HandFilter::compile(const FilterSet& f, const CustomGroups& custom) {
  HandFilter h;
  for (const uint8_t s : f.suits) h.suits_active_ |= s != 0 && s != 0xF;
  if (h.suits_active_) h.suits_ = f.suits;
  h.expression_ = filter_expression(f);
  FilterParse p = parse_filter(h.expression_, custom);
  if (!p.ok()) {
    h.error_ = p.error;
    h.error_pos_ = p.error_pos;
  } else if (p.expr) {
    h.expr_ = std::move(p.expr);
    h.fields_ = p.fields;
  }
  // PL6: hand_expr, hold'em range text, ANDed (left out with an error when it does not parse).
  if (const std::string he = trim(f.hand_expr); !he.empty()) {
    const gs::api::RangeParse rp = gs::api::parse_range(he);
    if (rp.status.ok() && rp.weights.size() == size_t(kNumCombos) && rp.combos > 0) {
      auto m = std::make_shared<std::vector<uint8_t>>(size_t(kNumCombos), 0);
      for (int c = 0; c < kNumCombos; ++c) (*m)[size_t(c)] = rp.weights[size_t(c)] > 0;
      FilterTerm t;
      t.kind = FilterTerm::Kind::kCombos;
      t.combos = std::move(m);
      FilterNode term = term_node(std::move(t));
      if (h.expr_) {
        FilterNode both;
        both.op = FilterNode::Op::kAnd;
        both.kids.push_back(std::move(*h.expr_));
        both.kids.push_back(std::move(term));
        h.expr_ = std::move(both);
      } else {
        h.expr_ = std::move(term);
      }
    } else if (h.error_.empty()) {
      h.error_ = "hand filter: " + (rp.status.ok() ? std::string("no combos") : rp.status.message);
      h.error_pos_ = -1;
    }
  }
  return h;
}

bool HandFilter::passes(const ComboFacts& f, int c) const {
  if (suits_active_ && !suits_pass(suits_, c)) return false;
  return !expr_ || eval_filter(*expr_, f, c);
}

std::vector<uint8_t> HandFilter::mask(const gs::api::NodeView& n, int seat) const {
  std::vector<uint8_t> m(size_t(kNumCombos), 1);
  if (!active()) return m;
  const ComboFacts f(n, seat);
  for (int c = 0; c < kNumCombos; ++c) m[size_t(c)] = passes(f, c) ? 1 : 0;
  return m;
}

// ---- Customize… text ------------------------------------------------------------------------------------------------

CustomParse parse_custom_groups(std::string_view text) {
  CustomParse out;
  std::vector<std::pair<int, CustomGroup>> lines;
  int no = 0;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t nl = text.find('\n', start);
    const std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
    ++no;
    const std::string l = trim(line);
    if (!l.empty()) {
      const size_t semi = l.find(';');
      CustomGroup g;
      if (semi == std::string::npos) {
        g.name = l, g.expression = l;
      } else {
        g.name = trim(std::string_view(l).substr(0, semi));
        g.expression = trim(normalize_suit_symbols(std::string_view(l).substr(semi + 1)));
      }
      if (semi == std::string::npos) g.expression = normalize_suit_symbols(g.expression);
      if (g.name.empty()) g.name = g.expression;
      if (g.name.find('"') != std::string::npos)
        out.errors.push_back("line " + std::to_string(no) + ": a name cannot contain '\"'");
      else if (g.expression.empty())
        out.errors.push_back("line " + std::to_string(no) + ": no expression after ';'");
      else
        lines.emplace_back(no, std::move(g));
    }
    if (nl == std::string_view::npos) break;
    start = nl + 1;
  }
  for (const auto& [n, g] : lines) out.groups.push_back(g);
  for (size_t i = 0; i < lines.size(); ++i) {
    for (size_t j = 0; j < i; ++j)
      if (lines[j].second.name == lines[i].second.name)
        out.errors.push_back("line " + std::to_string(lines[i].first) + ": the name \"" + lines[i].second.name +
                             "\" is used twice");
    // Parse the line as a reference to itself, so a cycle through other groups is found too.
    const FilterParse p = parse_filter("\"" + lines[i].second.name + "\"", out.groups);
    if (!p.ok()) {
      std::string e = p.error;
      const std::string prefix = "custom group \"" + lines[i].second.name + "\": ";
      if (e.starts_with(prefix)) e = e.substr(prefix.size());
      out.errors.push_back("line " + std::to_string(lines[i].first) + ": " + e);
    }
  }
  return out;
}

std::string custom_groups_text(const CustomGroups& groups) {
  std::string out;
  for (const auto& g : groups)
    out += (g.name == g.expression ? g.expression : g.name + "; " + g.expression) + "\n";
  return out;
}

// ---- PLO --------------------------------------------------------------------------------------------------

namespace {

const gs::api::CategoryDefs& plo_defs() {
  static const gs::api::CategoryDefs d = gs::api::category_defs("plo/1");
  return d;
}

std::string plo_pair_pl2(std::string_view key, std::string_view variant) {
  const int k = variant == "plo5" ? 5 : variant == "plo6" ? 6 : 4;
  if (key == "no_pair") return "$np";
  if (key == "one_pair") return "$1p";
  if (key == "two_pair") return "$2p";
  if (key == "trips") return "RRR" + std::string(size_t(std::max(0, k - 3)), '*') + "!RRRR" +
                             std::string(size_t(std::max(0, k - 4)), '*');
  if (key == "quads") return "RRRR" + std::string(size_t(std::max(0, k - 4)), '*');
  return "";
}

std::string plo_suits_key_pl2(std::string_view key, std::string_view variant) {
  for (const auto& c : plo_suit_chips(variant)) {
    if ((c.chip == PloSuitChip::kDs && key == "double_suited") ||
        (c.chip == PloSuitChip::kSs && key == "single_suited") ||
        (c.chip == PloSuitChip::kRainbow && key == "rainbow") ||
        (c.chip == PloSuitChip::kThreeSuited && key == "three_suited") ||
        (c.chip == PloSuitChip::kMonotone && key == "monotone") ||
        (c.chip == PloSuitChip::kTripleSuited && key == "triple_suited"))
      return c.pl2;
  }
  return "";
}

const CustomGroup* find_custom_group(const CustomGroups& custom, std::string_view name) {
  for (const auto& g : custom)
    if (g.name == name) return &g;
  return nullptr;
}

// Expands `"Custom Name"` references in a PLO filter expression using `custom`, checking for cycles.
// Returns nullopt on error (setting error / pos / len).
std::optional<std::string> expand_plo_custom_refs(std::string_view text, const std::string& variant,
                                                  const CustomGroups& custom, std::vector<std::string>& stack,
                                                  std::string& error, int& error_pos, int& error_len) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  bool in_brace = false;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '{') {
      in_brace = true;
      out += c;
      ++i;
      continue;
    }
    if (c == '}') {
      in_brace = false;
      out += c;
      ++i;
      continue;
    }
    if (!in_brace && c == '"') {
      const size_t close = text.find('"', i + 1);
      if (close == std::string_view::npos) {
        error = "missing closing quote";
        error_pos = int(i);
        error_len = 1;
        return std::nullopt;
      }
      const std::string name(text.substr(i + 1, close - i - 1));
      const CustomGroup* g = find_custom_group(custom, name);
      if (!g) {
        error = "unknown custom group '" + name + "'";
        error_pos = int(i);
        error_len = int(close - i + 1);
        return std::nullopt;
      }
      if (std::find(stack.begin(), stack.end(), name) != stack.end()) {
        error = "custom group \"" + name + "\" refers to itself";
        error_pos = int(i);
        error_len = int(close - i + 1);
        return std::nullopt;
      }
      stack.push_back(name);
      std::string sub_err;
      int sub_pos = -1, sub_len = 0;
      const auto sub = expand_plo_custom_refs(g->expression, variant, custom, stack, sub_err, sub_pos, sub_len);
      stack.pop_back();
      if (!sub) {
        error = "custom group \"" + name + "\": " + sub_err;
        error_pos = int(i);
        error_len = int(close - i + 1);
        return std::nullopt;
      }
      const gs::api::HandFilterCheck chk = gs::api::check_hand_filter(variant, *sub);
      if (!chk.status.ok()) {
        error = "custom group \"" + name + "\": " + chk.status.message;
        error_pos = int(i);
        error_len = int(close - i + 1);
        return std::nullopt;
      }
      if (chk.whole_pl2)
        out += "{" + chk.normalized + "}";
      else
        out += "(" + chk.normalized + ")";
      i = close + 1;
      continue;
    }
    out += c;
    ++i;
  }
  return out;
}

std::string wrap_plo_custom_term(const CustomGroup& g, const std::string& variant, const CustomGroups& custom,
                                 std::string* error) {
  std::vector<std::string> stack{g.name};
  std::string sub_err;
  int sub_pos = -1, sub_len = 0;
  const auto sub = expand_plo_custom_refs(g.expression, variant, custom, stack, sub_err, sub_pos, sub_len);
  if (!sub) {
    if (error && error->empty()) *error = "custom group \"" + g.name + "\": " + sub_err;
    return "";
  }
  const gs::api::HandFilterCheck chk = gs::api::check_hand_filter(variant, *sub);
  if (!chk.status.ok()) {
    if (error && error->empty()) *error = "custom group \"" + g.name + "\": " + chk.status.message;
    return "";
  }
  return chk.whole_pl2 ? ("{" + chk.normalized + "}") : ("(" + chk.normalized + ")");
}

}  // namespace

std::vector<PloSuitChipDef> plo_suit_chips(std::string_view variant) {
  if (variant == "plo5") {
    return {
        {PloSuitChip::kDs, "ds", "ds", "Double-suited ($ds: two suits of 2 cards)", "$ds"},
        {PloSuitChip::kSs, "ss", "ss", "Single-suited ($ss: one suit of 2 cards)", "$ss"},
        {PloSuitChip::kThreeSuited, "3s", "3s", "Three-suited (three cards of one suit)", "xxx**!xxxx*"},
        {PloSuitChip::kMonotone, "m", "m", "Monotone (four or more of one suit)", "xxxx*"},
    };
  }
  if (variant == "plo6") {
    return {
        {PloSuitChip::kDs, "ds", "ds", "Double-suited ($ds: two suits of 2 cards)", "$ds"},
        {PloSuitChip::kTripleSuited, "ts", "ts", "Triple-suited (three suits of 2 cards)", "xxyyzz"},
        {PloSuitChip::kThreeSuited, "3s", "3s", "Three-suited (three cards of one suit)", "xxx***!xxxx**"},
        {PloSuitChip::kMonotone, "m", "m", "Monotone (four or more of one suit)", "xxxx**"},
    };
  }
  return {
      {PloSuitChip::kDs, "ds", "ds", "Double-suited ($ds: xxyy)", "$ds"},
      {PloSuitChip::kSs, "ss", "ss", "Single-suited ($ss: xxyz)", "$ss"},
      {PloSuitChip::kRainbow, "r", "r", "Rainbow ($r: wxyz)", "$r"},
      {PloSuitChip::kThreeSuited, "3s", "3s", "Three-suited (xxxy)", "xxxy"},
      {PloSuitChip::kMonotone, "m", "m", "Monotone (xxxx)", "xxxx"},
  };
}

FilterSet toggled_suit_class(const FilterSet& f, PloSuitChip chip, bool solo, std::string_view variant) {
  FilterSet out = f;
  const uint8_t bit = uint8_t(1u << uint8_t(chip));
  if (solo) {
    out.suit_classes = (out.suit_classes == bit) ? 0u : bit;
  } else {
    out.suit_classes = uint8_t(out.suit_classes ^ bit);
  }
  if (out.suit_classes != 0 && plo_suit_class_expr(out.suit_classes, variant).empty()) out.suit_classes = 0;
  return out;
}

std::string combine_plo_filters(const std::string& a, const std::string& b, const std::string& variant) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  const std::string& v = variant.empty() ? std::string("plo4") : variant;
  auto wrap = [&](const std::string& x) -> std::string {
    const auto chk = gs::api::check_hand_filter(v, x);
    if (chk.status.ok() && chk.whole_pl2) return "{" + x + "}";
    return "(" + x + ")";
  };
  return wrap(a) + " && " + wrap(b);
}

std::string plo_suit_class_expr(uint8_t suit_classes, std::string_view variant) {
  if (suit_classes == 0) return "";
  const auto chips = plo_suit_chips(variant);
  std::string out;
  size_t active = 0;
  for (const auto& c : chips) {
    if ((suit_classes & (1u << uint8_t(c.chip))) != 0) {
      if (!out.empty()) out += ",";
      out += c.pl2;
      ++active;
    }
  }
  if (active == 0 || active == chips.size()) return "";
  return out;
}

std::string plo_picks_expression(const std::vector<RowPick>& picks, std::string* error, const CustomGroups& custom,
                                 const std::string& variant) {
  const std::string v = variant.empty() ? "plo4" : variant;
  static constexpr std::string_view kGroups[] = {"made", "draw", "flag", "pair", "suits", "eq", "ev", "custom"};
  std::string out;
  for (const std::string_view g : kGroups) {
    std::string pos, neg;
    int npos = 0;
    for (const auto& p : picks) {
      if (row_group(p.row) != g || p.row.size() <= g.size() + 1) continue;
      const std::string_view val = std::string_view(p.row).substr(g.size() + 1);
      std::string t;
      if (g == "eq" || g == "ev") {
        t = row_term(p.row);
      } else if (g == "pair") {
        const std::string pat = plo_pair_pl2(val, v);
        if (!pat.empty()) t = "{" + pat + "}";
      } else if (g == "suits") {
        const std::string pat = plo_suits_key_pl2(val, v);
        if (!pat.empty()) t = "{" + pat + "}";
      } else if (g == "custom") {
        const CustomGroup* cg = find_custom_group(custom, val);
        if (!cg) {
          if (error && error->empty())
            *error = custom.empty() ? "custom groups are not available for this query"
                                    : "unknown custom group '" + std::string(val) + "'";
          continue;
        }
        t = wrap_plo_custom_term(*cg, v, custom, error);
      } else {
        t = p.row;
      }
      if (t.empty()) continue;
      const bool compound = t.find(' ') != std::string::npos;
      if (p.negated) {
        neg += (neg.empty() ? "" : " && ") + std::string("!") + (compound ? "(" + t + ")" : t);
      } else {
        pos += (pos.empty() ? "" : " || ") + (t.find("&&") != std::string::npos ? "(" + t + ")" : t);
        ++npos;
      }
    }
    if (npos == 1 && pos.starts_with("(") && pos.ends_with(")")) pos = pos.substr(1, pos.size() - 2);
    for (const std::string& c : {pos, neg})
      if (!c.empty()) out += (out.empty() ? "" : " && ") + ("(" + c + ")");
  }
  return out;
}

std::string plo_filter_display_expression(const FilterSet& f, std::string_view variant) {
  if (f.picks.empty()) return trim(f.typed);
  const std::string_view v = variant.empty() ? "plo4" : variant;
  static constexpr std::string_view kGroups[] = {"made", "draw", "flag", "pair", "suits", "eq", "ev", "custom"};
  std::string out;
  for (const std::string_view g : kGroups) {
    std::string pos, neg;
    int npos = 0;
    for (const auto& p : f.picks) {
      if (row_group(p.row) != g || p.row.size() <= g.size() + 1) continue;
      const std::string_view val = std::string_view(p.row).substr(g.size() + 1);
      std::string t;
      if (g == "eq" || g == "ev") {
        t = row_term(p.row);
      } else if (g == "custom") {
        t = "\"" + std::string(val) + "\"";
      } else if (g == "pair") {
        const std::string pat = plo_pair_pl2(val, v);
        if (!pat.empty()) t = "{" + pat + "}";
      } else if (g == "suits") {
        const std::string pat = plo_suits_key_pl2(val, v);
        if (!pat.empty()) t = "{" + pat + "}";
      } else if (g == "flag") {
        // Keep flag: prefix so overlapping flags do not collide with exclusive draw classes in FilterParser.
        t = "flag:" + std::string(val);
      } else {
        t = std::string(val);
      }
      if (t.empty()) continue;
      const bool compound = t.find(' ') != std::string::npos;
      if (p.negated) {
        neg += (neg.empty() ? "" : " && ") + std::string("!") + (compound ? "(" + t + ")" : t);
      } else {
        pos += (pos.empty() ? "" : " || ") + (t.find("&&") != std::string::npos ? "(" + t + ")" : t);
        ++npos;
      }
    }
    if (npos == 1 && pos.starts_with("(") && pos.ends_with(")")) pos = pos.substr(1, pos.size() - 2);
    for (const std::string& c : {pos, neg})
      if (!c.empty()) out += (out.empty() ? "" : " && ") + ("(" + c + ")");
  }
  return out;
}

PloFilterText plo_filter_text(const FilterSet& f, const std::string& variant, const CustomGroups& custom) {
  PloFilterText out;
  auto set_error = [&](const char* part, const gs::api::HandFilterCheck& c, int shift) {
    out.error_part = part;
    out.error = c.status.message;
    if (!c.diagnostics.empty())
      out.error_pos = c.diagnostics[0].offset - shift, out.error_len = c.diagnostics[0].length;
  };
  auto add_warnings = [&](const gs::api::HandFilterCheck& c, int shift) {
    for (auto d : c.diagnostics)
      if (d.severity == 1) d.offset -= shift, out.warnings.push_back(std::move(d));
  };
  for (const uint8_t s : f.suits) out.suits_ignored |= s != 0 && s != 0xF;
  // The typed / picks part. Preserve leading whitespace on typed text so error_pos aligns with normalized input,
  // and check syntax on the unexpanded text first so custom-group expansion never shifts error byte offsets.
  std::string main;
  bool main_pl2 = false;
  const bool picks = !f.picks.empty();
  std::string pick_error;
  std::string raw_src = picks ? plo_picks_expression(f.picks, &pick_error, custom, variant)
                              : normalize_suit_symbols(f.typed);
  std::string src = raw_src;
  const bool non_empty_raw = !trim(raw_src).empty();
  if (!picks && non_empty_raw && raw_src.find('"') != std::string::npos) {
    // First validate outer syntax & non-custom terms against raw_src for exact error offsets.
    const gs::api::HandFilterCheck raw_chk = gs::api::check_hand_filter(variant, raw_src);
    if (!raw_chk.status.ok()) {
      set_error("typed", raw_chk, 0);
      src.clear();
    } else {
      std::vector<std::string> stack;
      std::string cerr;
      int cpos = -1, clen = 0;
      const auto expanded = expand_plo_custom_refs(raw_src, variant, custom, stack, cerr, cpos, clen);
      if (!expanded) {
        out.error_part = "typed";
        out.error = cerr;
        out.error_pos = cpos;
        out.error_len = clen;
        src.clear();
      } else {
        src = *expanded;
      }
    }
  }
  if (!pick_error.empty()) {
    out.error_part = "picks", out.error = pick_error;
  } else if (!src.empty() && !trim(src).empty() && out.error.empty()) {
    const gs::api::HandFilterCheck c = gs::api::check_hand_filter(variant, src);
    if (!c.status.ok()) {
      set_error(picks ? "picks" : "typed", c, 0);
    } else {
      main = c.normalized, main_pl2 = c.whole_pl2, out.reads |= c.reads;
      out.whole_pl2 = c.whole_pl2 && !picks;
      add_warnings(c, 0);
    }
  }
  // hand_expr: one PL2 expression, checked inside braces (offsets shifted back by the brace).
  std::string hand;
  if (const std::string he = trim(normalize_suit_symbols(f.hand_expr)); !he.empty()) {
    gs::api::HandFilterCheck c;
    if (he.find_first_of("{}") != std::string::npos) {
      c.status = {gs::api::Code::kParseError, "a hand expression has no braces", "1"};
      c.diagnostics.push_back({2, int32_t(he.find_first_of("{}")) + 1, 1, c.status.message});
    } else {
      c = gs::api::check_hand_filter(variant, "{" + he + "}");
    }
    if (!c.status.ok()) {
      if (out.error.empty()) set_error("hand_expr", c, 1);
    } else {
      hand = c.normalized;  // "{...}"
      add_warnings(c, 1);
    }
  }
  // PL7c: suit-class chips as a separate ANDed PL2 clause.
  std::string suit_clause;
  if (const std::string sc = plo_suit_class_expr(f.suit_classes, variant); !sc.empty()) {
    const gs::api::HandFilterCheck c = gs::api::check_hand_filter(variant, "{" + sc + "}");
    if (c.status.ok()) suit_clause = c.normalized;
  }
  auto join_and = [](std::string& acc, bool& acc_pl2, const std::string& next, bool next_pl2) {
    if (next.empty()) return;
    if (acc.empty()) {
      acc = next;
      acc_pl2 = next_pl2;
      return;
    }
    const std::string left = acc_pl2 ? "{" + acc + "}" : "(" + acc + ")";
    const std::string right = next_pl2 ? "{" + next + "}" : next;
    acc = left + " && " + right;
    acc_pl2 = false;
  };
  bool acc_pl2 = false;
  join_and(out.text, acc_pl2, main, main_pl2);
  join_and(out.text, acc_pl2, hand, false);
  join_and(out.text, acc_pl2, suit_clause, false);
  return out;
}

std::string plo_filter_caption(const FilterSet& f, const PloFilterText& compiled, std::string_view variant) {
  std::vector<std::string> parts;
  if (!f.picks.empty()) {
    auto label_for = [](std::string_view row_id) -> std::string {
      const std::string_view g = row_group(row_id);
      const std::string_view v = g.empty() ? row_id : row_id.substr(g.size() + 1);
      if (g == "made") {
        for (const auto& d : plo_defs().made)
          if (d.key == v) return d.label;
      } else if (g == "draw") {
        for (const auto& d : plo_defs().draw_classes)
          if (d.key == v) return d.label;
      } else if (g == "flag") {
        for (const auto& d : plo_defs().draw_flags)
          if (d.key == v) return d.label;
      }
      return std::string(v);
    };
    std::string ps;
    for (const auto& p : f.picks) {
      if (!ps.empty()) ps += ", ";
      if (p.negated) ps += "not ";
      ps += label_for(p.row);
    }
    if (!ps.empty()) parts.push_back(std::move(ps));
  } else if (!trim(f.typed).empty() && compiled.error.empty()) {
    parts.push_back(compiled.whole_pl2 ? ("{" + trim(f.typed) + "}") : trim(f.typed));
  }
  if (!trim(f.hand_expr).empty()) parts.push_back("{" + trim(f.hand_expr) + "}");
  if (!plo_suit_class_expr(f.suit_classes, variant).empty()) {
    std::string sc;
    for (const auto& c : plo_suit_chips(variant)) {
      if ((f.suit_classes & (1u << uint8_t(c.chip))) != 0) {
        if (!sc.empty()) sc += ", ";
        sc += c.label;
      }
    }
    if (!sc.empty()) parts.push_back(std::move(sc));
  }
  if (parts.empty()) return "";
  std::string out = "Filter: ";
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out += " · ";
    out += parts[i];
  }
  return out;
}

CustomGroups default_plo_custom_groups() {
  return {
      {"AAxx", "AA"},
      {"KKxx", "KK"},
      {"Rundowns", "$0g"},
      {"Double-suited aces", "AA:$ds"},
      {"Broadways", "[A-T][A-T][A-T][A-T]"},
  };
}

CustomParse parse_plo_custom_groups(std::string_view text, const std::string& variant) {
  CustomParse out;
  std::vector<std::pair<int, CustomGroup>> lines;
  int no = 0;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t nl = text.find('\n', start);
    const std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
    ++no;
    const std::string l = trim(line);
    if (!l.empty()) {
      const size_t semi = l.find(';');
      CustomGroup g;
      if (semi == std::string::npos) {
        g.name = l, g.expression = l;
      } else {
        g.name = trim(std::string_view(l).substr(0, semi));
        g.expression = trim(normalize_suit_symbols(std::string_view(l).substr(semi + 1)));
      }
      if (semi == std::string::npos) g.expression = normalize_suit_symbols(g.expression);
      if (g.name.empty()) g.name = g.expression;
      if (g.name.find('"') != std::string::npos)
        out.errors.push_back("line " + std::to_string(no) + ": a name cannot contain '\"'");
      else if (g.expression.empty())
        out.errors.push_back("line " + std::to_string(no) + ": no expression after ';'");
      else
        lines.emplace_back(no, std::move(g));
    }
    if (nl == std::string_view::npos) break;
    start = nl + 1;
  }
  for (const auto& [n, g] : lines) out.groups.push_back(g);
  for (size_t i = 0; i < lines.size(); ++i) {
    for (size_t j = 0; j < i; ++j)
      if (lines[j].second.name == lines[i].second.name)
        out.errors.push_back("line " + std::to_string(lines[i].first) + ": the name \"" + lines[i].second.name +
                             "\" is used twice");
    std::vector<std::string> stack{lines[i].second.name};
    std::string err;
    int pos = -1, len = 0;
    const auto expanded = expand_plo_custom_refs(lines[i].second.expression, variant, out.groups, stack, err, pos, len);
    if (!expanded) {
      out.errors.push_back("line " + std::to_string(lines[i].first) + ": " + err);
    } else {
      const gs::api::HandFilterCheck chk = gs::api::check_hand_filter(variant, *expanded);
      if (!chk.status.ok())
        out.errors.push_back("line " + std::to_string(lines[i].first) + ": " + chk.status.message);
    }
  }
  return out;
}

std::string filter_syntax_help() {
  return "Names: made hands (top_pair, two_pair, set …), draws (flush_draw, bdfd_2card, no_draw …), draw flags "
         "(flag:backdoor_flush_draw), custom groups (\"TRASH\").\n"
         "Values: eq > 75 (equity %), ev < 25 (EV in % of the pot); < <= > >=.\n"
         "Hands: A (any hand with an ace), AKs, QQ+, AhKh, A5s-A2s.\n"
         "Combine: a || b (either), a && b (both), !a (not), parentheses.\n"
         "Example: (top_pair || overpair) && !(flush_draw)";
}

std::string plo_filter_syntax_help() {
  return "PLO hand expression (whole box, or in {…} inside a compound filter):\n"
         "  Patterns: AA**, AK**:$ds, [A-T][A-T], RROO, AxKxQyJz, AsKhQdJc\n"
         "  Macros: $ds (xxyy, double-suited), $ss (xxyz, single-suited), $r (wxyz, rainbow),\n"
         "          $np (!RR, no pair), $1p (one pair), $2p (two pair), $0g/$1g/$2g (rundowns).\n"
         "  Top-%: 15%, 5%-15%, 15%plo4_eq_v1. Operators: , (union), : (and), ! (not), @50 (weight).\n"
         "Categories: made:top_set, draw:wrap, flag:nuts, flag:nut_flush_blocker, \"Custom group\".\n"
         "Values: eq >= 50 (equity %), ev > 25 (EV in % of pot). Combine with &&, ||, !, ( ).\n"
         "Example: {AA**:$ds} && (top_set || wrap)";
}

// ---- LiveFilterEditor (plo_ui.md §6.1, D-8) ----------------------------------------------------------------

void LiveFilterEditor::set_committed(const FilterSet& f) {
  committed_ = f;
  draft_.clear();
  error_.clear();
  error_pos_ = -1;
  error_len_ = 0;
  using_last_valid_ = false;
  converted_suits_ = false;
}

bool LiveFilterEditor::edit(const std::string& text, bool is_omaha, const std::string& variant,
                            const CustomGroups& custom) {
  converted_suits_ = false;
  std::string t = is_omaha ? normalize_suit_symbols(text, &converted_suits_) : text;
  draft_ = t;
  while (!t.empty() && (t.back() == ' ' || t.back() == '\n' || t.back() == '\r')) t.pop_back();
  const std::string trimmed = trim(t);
  if (trimmed.empty()) {
    error_.clear();
    error_pos_ = -1;
    error_len_ = 0;
    using_last_valid_ = false;
    const FilterSet next = with_typed(committed_, "");
    if (next == committed_) return false;
    committed_ = next;
    return true;
  }
  if (is_omaha) {
    // Pass untrimmed normalized text to plo_filter_text so error_pos aligns with draft_.
    FilterSet probe = with_typed(committed_, t);
    const std::string v = variant.empty() ? "plo4" : variant;
    const PloFilterText p = plo_filter_text(probe, v, custom);
    if (!p.error.empty() && p.error_part == "typed") {
      // Keep the last valid committed filter while typing (D-8).
      error_ = p.error;
      error_pos_ = p.error_pos;
      error_len_ = p.error_len;
      using_last_valid_ = true;
      return false;
    }
    error_.clear();
    error_pos_ = -1;
    error_len_ = 0;
    using_last_valid_ = false;
    const std::string cur_disp = plo_filter_display_expression(committed_, v);
    if (trimmed == cur_disp) return false;
    committed_ = with_typed(committed_, trimmed);
    return true;
  }
  const FilterParse p = parse_filter(trimmed, custom);
  if (!p.ok()) {
    error_ = "Column " + std::to_string(p.error_pos + 1) + ": " + p.error;
    error_pos_ = p.error_pos;
    error_len_ = 1;
    using_last_valid_ = true;
    return false;
  }
  error_.clear();
  error_pos_ = -1;
  error_len_ = 0;
  using_last_valid_ = false;
  if (trimmed == filter_expression(committed_)) return false;
  committed_ = with_typed(committed_, trimmed);
  return true;
}

bool LiveFilterEditor::commit(bool is_omaha, const std::string& variant, const CustomGroups& custom) {
  (void)is_omaha;
  (void)variant;
  (void)custom;
  if (!using_last_valid_) return false;
  // Committing with an invalid expression drops the typed hand clause and clears error/draft (plo_ui.md §6.1, D-8).
  using_last_valid_ = false;
  error_.clear();
  error_pos_ = -1;
  error_len_ = 0;
  draft_.clear();
  committed_ = with_typed(committed_, "");
  return true;
}

}  // namespace gs::app
