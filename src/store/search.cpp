#include "gpusolver/cards.hpp"
#include "store/search.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

#include "gsol/json.hpp"

namespace gs::store {

namespace json = solfile::json;

std::string lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool Record::missing() const {
  if (files.empty()) return true;
  for (const FileRow& f : files)
    if (!f.missing) return false;
  return true;
}
int64_t Record::bytes() const {
  int64_t b = 0;
  for (const FileRow& f : files) b = std::max(b, f.bytes);
  return b;
}

namespace {

int rank_of(char c) {
  static constexpr std::string_view kRanks = "23456789TJQKA";
  const size_t r = kRanks.find(char(std::toupper(static_cast<unsigned char>(c))));
  return r == std::string_view::npos ? -1 : int(r);
}

std::optional<double> parse_number(const std::string& s) {
  if (s.empty()) return std::nullopt;
  char* end = nullptr;
  const double d = std::strtod(s.c_str(), &end);
  if (!end || *end != '\0' || !(d >= 0) || d != d) return std::nullopt;
  return d;
}

api::Status invalid(const std::string& message, const std::string& location) {
  return {api::Code::kInvalidArgument, message, location};
}

std::string basename(const std::string& p) {
  const size_t s = p.find_last_of('/');
  return s == std::string::npos ? p : p.substr(s + 1);
}

}  // namespace

std::vector<int> board_ranks(const std::string& board) {
  std::vector<int> out;
  for (size_t i = 0; i + 1 < board.size(); i += 2) out.push_back(rank_of(board[i]));
  return out;
}

api::Status parse_search(const std::string& text, std::vector<Token>& out) {
  std::istringstream in(text);
  std::string t;
  while (in >> t) {
    Token tok;
    tok.text = t;
    const std::string lt = lower(t);
    if (lt.rfind("explo<=", 0) == 0 || lt.rfind("explo<", 0) == 0) {
      const bool le = lt.rfind("explo<=", 0) == 0;
      const auto n = parse_number(t.substr(le ? 7 : 6));
      if (!n) return invalid("explo needs a number of % pot: " + t, t);
      tok.kind = le ? Token::kExploLe : Token::kExploLt;
      tok.number = *n;
      out.push_back(std::move(tok));
      continue;
    }
    const size_t colon = t.find(':');
    if (colon == std::string::npos) {
      tok.kind = Token::kWord;
      tok.value = lt;
      out.push_back(std::move(tok));
      continue;
    }
    const std::string key = lt.substr(0, colon), val = t.substr(colon + 1);
    if (val.empty()) return invalid("empty filter: " + t, t);
    if (key == "board") {
      bool all_ranks = true;
      for (char c : val) all_ranks = all_ranks && rank_of(c) >= 0;
      const auto cards = parse_cards(val);
      if (cards && !cards->empty() && cards->size() <= 5) {
        tok.kind = Token::kBoardCards;
        tok.cards = *cards;
      } else if (all_ranks && val.size() <= 5) {
        tok.kind = Token::kBoardRanks;
        for (char c : val) tok.ranks.push_back(rank_of(c));
      } else {
        return invalid("board: needs ranks (K72) or cards (Ks7d2c): " + t, t);
      }
    } else if (key == "tag") {
      tok.kind = Token::kTag;
      tok.value = lower(val);
    } else if (key == "spot") {
      tok.kind = Token::kSpot;
      tok.value = val;
    } else if (key == "family") {
      tok.kind = Token::kFamily;
      tok.value = val;
    } else if (key == "engine") {
      tok.kind = Token::kEngine;
      tok.value = val;
    } else if (key == "mode") {
      const std::string m = lower(val);
      if (m != "standard" && m != "full" && m != "lean" && m != "no_rivers" && m != "no_turns" && m != "preflop_only")
        return invalid("mode: standard, full, lean, no_rivers, no_turns or preflop_only: " + t, t);
      tok.kind = Token::kMode;
      tok.value = m;
    } else if (key == "is") {
      if (lower(val) != "missing") return invalid("unknown filter " + t + " (is:missing)", t);
      tok.kind = Token::kMissing;
    } else {
      return invalid("unknown filter " + key + ":", t);
    }
    out.push_back(std::move(tok));
  }
  return {};
}

api::Status parse_query(const std::string& text, Query& q) {
  q = Query{};
  json::Value v;
  try {
    v = json::parse(text);
  } catch (const json::ParseError& e) {
    return {api::Code::kParseError, std::string("gs.store.query/1: ") + e.what(), ""};
  }
  if (!v.is_object()) return invalid("gs.store.query/1 must be an object", "");
  const json::Value* schema = v.find("schema");
  if (!schema || !schema->is_string() || schema->as_string() != "gs.store.query/1")
    return invalid("schema must be gs.store.query/1", "schema");
  for (const auto& [k, m] : v.as_object()) {
    auto type_error = [&](const char* what) { return invalid(k + " must be " + what, k); };
    if (k == "schema") continue;
    if (k == "text") {
      if (!m.is_string()) return type_error("a string");
      if (api::Status st = parse_search(m.as_string(), q.tokens); !st.ok()) return st;
    } else if (k == "solution_id" || k == "spot_key" || k == "family_key" || k == "folder") {
      if (!m.is_string()) return type_error("a string");
      (k == "solution_id" ? q.solution_id
       : k == "spot_key"  ? q.spot_key
       : k == "family_key" ? q.family_key
                           : q.folder) = m.as_string();
    } else if (k == "tags") {
      if (!m.is_array()) return type_error("an array of strings");
      for (const json::Value& t : m.as_array()) {
        if (!t.is_string()) return type_error("an array of strings");
        q.tags.push_back(lower(t.as_string()));
      }
    } else if (k == "max_exploitability_pct") {
      if (!m.is_number() || m.as_number() < 0) return type_error("a number >= 0");
      q.max_exploitability_pct = m.as_number();
    } else if (k == "include_missing" || k == "descending") {
      if (!m.is_bool()) return type_error("a boolean");
      (k == "include_missing" ? q.include_missing : q.descending) = m.as_bool();
    } else if (k == "order_by") {
      static const char* kOrders[] = {"created", "title", "exploitability", "board", "bytes"};
      if (!m.is_string() || std::find(std::begin(kOrders), std::end(kOrders), m.as_string()) == std::end(kOrders))
        return type_error("created, title, exploitability, board or bytes");
      q.order_by = m.as_string();
    } else if (k == "offset" || k == "limit") {
      int64_t n;
      try {
        n = m.as_int(k);
      } catch (const std::invalid_argument&) {
        return type_error("an integer");
      }
      if (k == "offset") {
        if (n < 0) return type_error("an integer >= 0");
        q.offset = n;
      } else {
        if (n < 1 || n > 10000) return type_error("an integer in [1, 10000]");
        q.limit = n;
      }
    } else if (k == "include") {
      if (!m.is_array()) return type_error("an array");
      for (const json::Value& t : m.as_array()) {
        const std::string s = t.is_string() ? t.as_string() : std::string();
        if (s == "spot") q.include_spot = true;
        else if (s == "provenance") q.include_provenance = true;
        else if (s == "nodes") q.include_nodes = true;
        else return type_error("a list of spot, provenance, nodes");
      }
    } else {
      return invalid("unknown member " + k, k);
    }
  }
  return {};
}

namespace {

bool board_matches(const Token& t, const std::string& board) {
  if (t.kind == Token::kBoardRanks) {
    const std::vector<int> br = board_ranks(board);
    if (br.size() < t.ranks.size()) return false;
    std::vector<int> a(br.begin(), br.begin() + std::ptrdiff_t(t.ranks.size())), b = t.ranks;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return a == b;
  }
  const auto cards = parse_cards(board);
  if (!cards || cards->size() < t.cards.size()) return false;
  std::vector<Card> a(cards->begin(), cards->begin() + std::ptrdiff_t(t.cards.size())), b = t.cards;
  std::sort(a.begin(), a.end());
  std::sort(b.begin(), b.end());
  return a == b;
}

bool has_tag(const Record& r, const std::string& lt) {
  for (const std::string& t : r.tags)
    if (lower(t) == lt) return true;
  return false;
}

bool token_matches(const Token& t, const Record& r) {
  switch (t.kind) {
    case Token::kBoardRanks:
    case Token::kBoardCards: return board_matches(t, r.board);
    case Token::kTag: return has_tag(r, t.value);
    case Token::kSpot: return r.spot_key == t.value;
    case Token::kFamily: return !r.family_key.empty() && r.family_key.rfind(t.value, 0) == 0;
    case Token::kEngine: return r.engine == t.value;
    case Token::kMode: return r.save_mode == t.value;
    case Token::kExploLt: return r.exploitability_pct && *r.exploitability_pct < t.number;
    case Token::kExploLe: return r.exploitability_pct && *r.exploitability_pct <= t.number;
    case Token::kMissing: return r.missing();
    case Token::kWord:
      if (lower(r.title).find(t.value) != std::string::npos) return true;
      for (const FileRow& f : r.files)
        if (lower(basename(f.path)).find(t.value) != std::string::npos) return true;
      return false;
  }
  return false;
}

}  // namespace

bool matches(const Query& q, const Record& r) {
  if (q.solution_id && r.solution_id != *q.solution_id) return false;
  if (q.spot_key && r.spot_key != *q.spot_key) return false;
  if (q.family_key && r.family_key != *q.family_key) return false;
  for (const std::string& t : q.tags)
    if (!has_tag(r, t)) return false;
  if (q.folder) {
    std::string f = *q.folder;
    while (!f.empty() && f.back() == '/') f.pop_back();
    bool any = false;
    for (const FileRow& x : r.files)
      any = any || (x.relative && (f.empty() || x.relative->rfind(f + "/", 0) == 0));
    if (!any) return false;
  }
  if (q.max_exploitability_pct && !(r.exploitability_pct && *r.exploitability_pct <= *q.max_exploitability_pct))
    return false;
  if (!q.include_missing && r.missing()) return false;
  for (const Token& t : q.tokens)
    if (!token_matches(t, r)) return false;
  return true;
}

void order(const Query& q, std::vector<const Record*>& rs) {
  const bool desc = q.descending;
  auto cmp = [&](const Record* a, const Record* b) -> bool {
    int c = 0;
    if (q.order_by == "title") c = a->title.compare(b->title);
    else if (q.order_by == "board") c = a->board.compare(b->board);
    else if (q.order_by == "bytes") c = a->bytes() < b->bytes() ? -1 : a->bytes() > b->bytes() ? 1 : 0;
    else if (q.order_by == "exploitability") {
      // Records without a value go last in either direction.
      if (a->exploitability_pct.has_value() != b->exploitability_pct.has_value()) return a->exploitability_pct.has_value();
      if (a->exploitability_pct && *a->exploitability_pct != *b->exploitability_pct)
        c = *a->exploitability_pct < *b->exploitability_pct ? -1 : 1;
    } else {
      c = a->created.compare(b->created);
    }
    if (c != 0) return desc ? c > 0 : c < 0;
    return a->solution_id < b->solution_id;
  };
  std::stable_sort(rs.begin(), rs.end(), cmp);
}

}  // namespace gs::store
