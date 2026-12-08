#include "api/stub/stub_game.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"

namespace gs::api::stub {

namespace {

constexpr const char* kSrpOop =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
constexpr const char* kSrpIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

// ---- tolerant JSON scanning (enough for gs.spot/2 golden-like input; E4 owns the real parser) ----
size_t find_key(const std::string& j, std::string_view key, size_t from = 0) {
  const std::string pat = "\"" + std::string(key) + "\"";
  size_t p = j.find(pat, from);
  while (p != std::string::npos) {
    size_t q = p + pat.size();
    while (q < j.size() && std::isspace(static_cast<unsigned char>(j[q]))) ++q;
    if (q < j.size() && j[q] == ':') return q + 1;
    p = j.find(pat, p + 1);
  }
  return std::string::npos;
}
std::optional<std::string> string_at(const std::string& j, size_t p) {
  while (p < j.size() && std::isspace(static_cast<unsigned char>(j[p]))) ++p;
  if (p >= j.size() || j[p] != '"') return std::nullopt;
  std::string out;
  for (++p; p < j.size() && j[p] != '"'; ++p) {
    if (j[p] == '\\' && p + 1 < j.size()) ++p;
    out.push_back(j[p]);
  }
  return out;
}
std::optional<double> number_at(const std::string& j, size_t p) {
  while (p < j.size() && std::isspace(static_cast<unsigned char>(j[p]))) ++p;
  if (p >= j.size()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(j.c_str() + p, &end);
  if (end == j.c_str() + p) return std::nullopt;
  return v;
}

uint64_t mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}
uint64_t hash_str(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (char c : s) h = (h ^ uint8_t(c)) * 1099511628211ull;
  return h;
}
// The objects of the array that starts at or after `p` (the value of a key found by find_key): [begin, end)
// spans of its top-level members that are objects, strings skipped.
std::vector<std::pair<size_t, size_t>> object_spans(const std::string& j, size_t p) {
  std::vector<std::pair<size_t, size_t>> out;
  while (p < j.size() && std::isspace(static_cast<unsigned char>(j[p]))) ++p;
  if (p >= j.size() || j[p] != '[') return out;
  int depth = 0;
  bool in_str = false;
  size_t begin = 0;
  for (size_t i = p; i < j.size(); ++i) {
    const char c = j[i];
    if (in_str) {
      if (c == '\\') ++i;
      else if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') in_str = true;
    else if (c == '{' || c == '[') {
      if (depth == 1 && c == '{') begin = i;
      ++depth;
    } else if (c == '}' || c == ']') {
      --depth;
      if (depth == 1 && c == '}') out.emplace_back(begin, i + 1);
      if (depth == 0) break;
    }
  }
  return out;
}

double unit(uint64_t h) { return double(h >> 11) * (1.0 / 9007199254740992.0); }

int class_of(int combo) {
  const Hole h = combo_hole(combo);
  const int r1 = rank_of(h.c1), r2 = rank_of(h.c2);
  const int hi = std::max(r1, r2), lo = std::min(r1, r2);
  const int row = 12 - hi, col = 12 - lo;
  if (hi == lo) return row * 13 + row;
  return suit_of(h.c1) == suit_of(h.c2) ? row * 13 + col : col * 13 + row;
}

std::string card_str(int c) { return card_string(Card(c)); }

}  // namespace

// Structural check (the stub is not a validator; E4 owns that): empty text (the default spot), or one JSON
// object with balanced braces and
// brackets outside strings, nothing after it, and a "schema": "gs.spot/2" member (top level or, for a
// gs.spotdoc/2 document, inside "spot").
void check_spot_shape(const std::string& j) {
  size_t b = 0, e = j.size();
  while (b < e && std::isspace(static_cast<unsigned char>(j[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(j[e - 1]))) --e;
  if (b == e) return;  // empty: the default spot (fields below fall back to S3 QsJh2h)
  if (j[b] != '{') throw std::invalid_argument("spot: not a JSON object");
  std::string stack;
  bool in_str = false;
  for (size_t i = b; i < e; ++i) {
    const char c = j[i];
    if (in_str) {
      if (c == '\\') ++i;
      else if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') in_str = true;
    else if (c == '{' || c == '[') stack.push_back(c);
    else if (c == '}' || c == ']') {
      if (stack.empty() || stack.back() != (c == '}' ? '{' : '[')) throw std::invalid_argument("spot: malformed JSON");
      stack.pop_back();
      if (stack.empty() && i + 1 != e) throw std::invalid_argument("spot: trailing characters after the JSON object");
    }
  }
  if (in_str || !stack.empty()) throw std::invalid_argument("spot: truncated JSON");
  bool schema_ok = false;
  for (size_t p = find_key(j, "schema"); p != std::string::npos && !schema_ok; p = find_key(j, "schema", p))
    schema_ok = string_at(j, p) == std::optional<std::string>("gs.spot/2");
  if (!schema_ok) throw std::invalid_argument("spot: no \"schema\": \"gs.spot/2\" member");
}

StubSpot parse_stub_spot(const std::string& j) {
  check_spot_shape(j);
  StubSpot s;
  s.spot_json = j;
  std::string board = "QsJh2h";
  if (size_t p = find_key(j, "board"); p != std::string::npos)
    if (auto v = string_at(j, p)) board = *v;
  auto cards = parse_cards(board);
  if (!cards || cards->size() < 3 || cards->size() > 5) throw std::invalid_argument("bad board: " + board);
  if (popcount(mask_of(*cards)) != int(cards->size())) throw std::invalid_argument("duplicate board card");
  for (Card c : *cards) s.board.push_back(c);
  const size_t start = find_key(j, "start");
  if (size_t p = find_key(j, "pot", start == std::string::npos ? 0 : start); p != std::string::npos)
    if (auto v = number_at(j, p)) s.pot = int64_t(std::llround(*v));
  // seats[0] is OOP, seats[1] IP (gs.spot/2 lists seats in postflop action order).
  s.ranges = {kSrpOop, kSrpIp};
  if (const size_t seats = find_key(j, "seats"); seats != std::string::npos) {
    const auto spans = object_spans(j, seats);
    for (size_t i = 0; i < spans.size() && i < 2; ++i) {
      const std::string o = j.substr(spans[i].first, spans[i].second - spans[i].first);
      if (size_t p = find_key(o, "id"); p != std::string::npos)
        if (auto v = string_at(o, p)) s.seat_ids[i] = *v;
      if (size_t p = find_key(o, "stack"); p != std::string::npos && i == 0)
        if (auto v = number_at(o, p)) s.stack = int64_t(std::llround(*v));
      if (size_t p = find_key(o, "range"); p != std::string::npos)
        if (auto v = string_at(o, p)) s.ranges[i] = *v;
    }
  }
  if (s.pot <= 0 || s.stack <= 0) throw std::invalid_argument("pot and stack must be positive");
  for (int i = 0; i < 2; ++i) {
    const Range rg = Range::parse(s.ranges[i]);  // throws RangeParseError (an invalid_argument)
    s.weights[i].assign(rg.weights().begin(), rg.weights().end());
  }
  return s;
}

StubGame::StubGame(StubSpot spot) : spot_(std::move(spot)) {}

GameState StubGame::root() const {
  GameState s;
  s.board = spot_.board;
  s.street = spot_.board.size() == 3 ? Street::kFlop : spot_.board.size() == 4 ? Street::kTurn : Street::kRiver;
  return s;
}

std::vector<Action> StubGame::actions(const GameState& s) const {
  std::vector<Action> out;
  if (s.kind != NodeKind::kDecision) return out;
  const int a = s.actor, o = 1 - a;
  const int64_t behind = spot_.stack - s.total_commit[a];
  const int64_t opp_behind = spot_.stack - s.total_commit[o];
  const int64_t to_call = s.street_commit[o] - s.street_commit[a];
  const int64_t pot_now = pot(s);
  auto make = [&](ActionKind k, int64_t street_to) {
    Action x;
    x.kind = k;
    x.seat = a;
    x.street_to = street_to;
    x.total_commit = s.total_commit[a] + (street_to - s.street_commit[a]);
    switch (k) {
      case ActionKind::kFold: x.token = "F"; x.pio_token = "f"; x.label = "Fold"; break;
      case ActionKind::kCheck: x.token = "X"; x.pio_token = "c"; x.label = "Check"; break;
      case ActionKind::kCall:
        x.token = "C";
        x.pio_token = "c";
        x.label = "Call";
        x.total_commit = s.total_commit[a] + to_call;
        x.street_to = s.street_commit[o];
        break;
      case ActionKind::kBet:
      case ActionKind::kRaise:
      case ActionKind::kAllIn: {
        const char t = k == ActionKind::kBet ? 'B' : k == ActionKind::kRaise ? 'R' : 'A';
        x.token = t + std::to_string(street_to);
        x.pio_token = "b" + std::to_string(x.total_commit);
        x.label = (k == ActionKind::kBet ? "Bet " : k == ActionKind::kRaise ? "Raise to " : "All-in ") +
                  std::to_string(street_to);
        // bet: size / pot before; raise: raise-to / pot after calling (gui.md §2.13)
        const double denom = to_call > 0 ? double(pot_now + to_call) : double(pot_now);
        x.pot_fraction = denom > 0 ? double(street_to - (to_call > 0 ? 0 : s.street_commit[a])) / denom : 0;
        if (to_call > 0) x.pot_fraction = denom > 0 ? double(street_to) / denom : 0;
        const double f = x.pot_fraction;
        x.bucket = k == ActionKind::kAllIn ? SizeBucket::kAllIn
                   : f < 0.40              ? SizeBucket::kSmall
                   : f <= 0.80             ? SizeBucket::kMedium
                   : f <= 1.25             ? SizeBucket::kLarge
                                           : SizeBucket::kOverbet;
        break;
      }
    }
    return x;
  };
  const int64_t allin_to = s.street_commit[a] + behind;
  if (to_call == 0) {
    out.push_back(make(ActionKind::kCheck, s.street_commit[a]));
    if (behind > 0 && opp_behind > 0) {
      const double frac = s.street == Street::kFlop ? 0.33 : 0.75;
      const int64_t bet = std::max<int64_t>(1, std::llround(frac * double(pot_now)));
      if (bet >= behind) out.push_back(make(ActionKind::kAllIn, allin_to));
      else out.push_back(make(ActionKind::kBet, s.street_commit[a] + bet));
    }
  } else {
    out.push_back(make(ActionKind::kFold, s.street_commit[a]));
    out.push_back(make(ActionKind::kCall, s.street_commit[o]));
    const bool can_raise = s.street != Street::kFlop && s.raises < 1 && opp_behind > to_call && behind > to_call;
    if (can_raise) {
      const int64_t raise_to = 3 * s.street_commit[o];
      if (raise_to - s.street_commit[a] >= behind) out.push_back(make(ActionKind::kAllIn, allin_to));
      else out.push_back(make(ActionKind::kRaise, raise_to));
    }
  }
  return out;
}

GameState StubGame::apply(const GameState& s, const Action& x) const {
  GameState n = s;
  const int a = s.actor, o = 1 - a;
  auto close_street = [&](GameState& g) {
    g.actor = -1;
    if (g.board.size() >= 5) g.kind = NodeKind::kTerminalShowdown;
    else g.kind = NodeKind::kChance;
  };
  switch (x.kind) {
    case ActionKind::kFold:
      n.kind = NodeKind::kTerminalFold;
      n.folder = a;
      n.actor = -1;
      break;
    case ActionKind::kCheck:
      if (a == 0) {
        n.oop_checked = true;
        n.actor = 1;
      } else {
        close_street(n);
      }
      break;
    case ActionKind::kCall: {
      const int64_t d = s.street_commit[o] - s.street_commit[a];
      n.street_commit[a] += d;
      n.total_commit[a] += d;
      if (n.total_commit[a] >= spot_.stack || n.total_commit[o] >= spot_.stack) n.allin_called = true;
      close_street(n);
      break;
    }
    default: {
      const int64_t d = x.street_to - s.street_commit[a];
      n.street_commit[a] = x.street_to;
      n.total_commit[a] += d;
      if (x.kind == ActionKind::kRaise || (x.kind == ActionKind::kAllIn && s.street_commit[o] > 0)) ++n.raises;
      n.actor = o;
      break;
    }
  }
  return n;
}

GameState StubGame::deal(const GameState& s, int card) const {
  GameState n = s;
  n.board.push_back(card);
  n.street = Street(int(s.street) + 1);
  n.street_commit = {0, 0};
  n.raises = 0;
  n.oop_checked = false;
  if (s.allin_called) {
    n.kind = n.board.size() >= 5 ? NodeKind::kTerminalShowdown : NodeKind::kChance;
    n.actor = -1;
  } else {
    n.kind = NodeKind::kDecision;
    n.actor = 0;
  }
  return n;
}

int StubGame::representative(const std::vector<int>& board, int card) const {
  // The engine's rule (isomorphism.hpp): (a b) is a symmetry when it maps the root board (the spot board,
  // the first spot_.board.size() cards) to itself and no card dealt after the root has suit a or b.
  const size_t root_n = std::min(spot_.board.size(), board.size());
  std::array<uint16_t, 4> ranks{};
  std::array<bool, 4> used_after_root{};
  for (size_t i = 0; i < board.size(); ++i) {
    const Card c = Card(board[i]);
    if (i < root_n)
      ranks[suit_of(c)] |= uint16_t(1u << rank_of(c));
    else
      used_after_root[suit_of(c)] = true;
  }
  const int s = suit_of(Card(card));
  if (used_after_root[size_t(s)]) return card;
  for (int t = 0; t < s; ++t)
    if (!used_after_root[size_t(t)] && ranks[size_t(t)] == ranks[size_t(s)]) return make_card(rank_of(Card(card)), t);
  return card;
}

std::optional<StubGame::Walk> StubGame::walk(const std::string& path_in, Status& err) const {
  err = {};
  Walk w;
  w.states.push_back(root());
  std::vector<std::string> toks;
  std::string path = path_in;
  bool pio = path.rfind("r:0", 0) == 0;
  if (pio) {
    path = path.size() > 3 ? path.substr(4) : "";
    size_t p = 0;
    while (p < path.size()) {
      size_t q = path.find(':', p);
      if (q == std::string::npos) q = path.size();
      toks.push_back(path.substr(p, q - p));
      p = q + 1;
    }
  } else if (path != "-" && !path.empty()) {
    size_t p = 0;
    while (p <= path.size()) {
      size_t q = path.find('/', p);
      if (q == std::string::npos) q = path.size();
      toks.push_back(path.substr(p, q - p));
      p = q + 1;
    }
  }
  for (const std::string& t : toks) {
    const GameState& s = w.states.back();
    if (s.kind == NodeKind::kChance) {
      std::string ct = t;
      if (!pio) {
        if (ct.size() != 3 || ct[0] != 'D') {
          err = {Code::kNotFound, "expected a dealt card", t};
          return std::nullopt;
        }
        ct = ct.substr(1);
      }
      auto c = parse_card(ct);
      if (!c || std::find(s.board.begin(), s.board.end(), int(*c)) != s.board.end()) {
        err = {Code::kNotFound, "card not available here", t};
        return std::nullopt;
      }
      Step st;
      st.card = *c;
      st.token = "D" + card_str(*c);
      st.pio_token = card_str(*c);
      w.steps.push_back(st);
      w.states.push_back(deal(s, *c));
      continue;
    }
    if (s.kind != NodeKind::kDecision) {
      err = {Code::kNotFound, "path continues past a terminal node", t};
      return std::nullopt;
    }
    bool found = false;
    for (const Action& a : actions(s)) {
      if ((!pio && a.token == t) || (pio && a.pio_token == t)) {
        Step st;
        st.action = a;
        st.token = a.token;
        st.pio_token = a.pio_token;
        w.steps.push_back(st);
        w.states.push_back(apply(s, a));
        found = true;
        break;
      }
    }
    if (!found) {
      err = {Code::kNotFound, "no such action here", t};
      return std::nullopt;
    }
  }
  return w;
}

std::string StubGame::canonical(const Walk& w) const {
  if (w.steps.empty()) return "-";
  std::string out;
  for (const Step& s : w.steps) out += (out.empty() ? "" : "/") + s.token;
  return out;
}

std::string StubGame::pio_id(const Walk& w) const {
  std::string out = "r:0";
  for (const Step& s : w.steps) out += ":" + s.pio_token;
  return out;
}

namespace {
// Walks `w` mapping each dealt card through the permutation so far to its representative: the resolved
// tokens and the final display -> solved suit permutation.
template <typename F>
std::array<uint8_t, 4> resolve_walk(const StubGame& g, const StubGame::Walk& w, F&& token) {
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  std::vector<int> board = g.spot().board;
  for (const Step& s : w.steps) {
    std::string tok = s.token;
    if (s.card >= 0) {
      const int c = make_card(rank_of(Card(s.card)), perm[suit_of(Card(s.card))]);
      const int r = g.representative(board, c);
      if (r != c) {
        const auto sw = suit_swap(suit_of(Card(c)), suit_of(Card(r)));
        std::array<uint8_t, 4> np{};
        for (int i = 0; i < 4; ++i) np[i] = sw[perm[i]];
        perm = np;
      }
      board.push_back(r);
      tok = "D" + card_str(r);
    }
    token(tok);
  }
  return perm;
}
}  // namespace

std::string StubGame::resolved(const Walk& w) const {
  if (w.steps.empty()) return "-";
  std::string out;
  resolve_walk(*this, w, [&](const std::string& tok) { out += (out.empty() ? "" : "/") + tok; });
  return out;
}

std::array<uint8_t, 4> StubGame::suit_perm(const Walk& w) const {
  return resolve_walk(*this, w, [](const std::string&) {});
}

void StubGame::strategy(const std::string& prefix, int n, uint32_t iteration, int combo, float* out) const {
  const uint64_t h = hash_str(prefix);
  const int cls = class_of(combo);
  const double mix = double(iteration) / (double(iteration) + 30.0);
  double total = 0;
  for (int a = 0; a < n; ++a) {
    const double base = unit(mix64(h ^ (uint64_t(cls) << 8) ^ uint64_t(a)));
    const double noise = 0.15 * unit(mix64(h ^ (uint64_t(combo) << 20) ^ uint64_t(a + 97)));
    const double target = std::pow(base + noise, 3.0) + 1e-3;
    out[a] = float(target);
    total += target;
  }
  for (int a = 0; a < n; ++a) out[a] = float((1.0 - mix) / n + mix * out[a] / total);
}

StubCounts stub_counts(const StubGame& g, bool iso) {
  StubCounts c;
  // Template decisions per street (chance nodes collapse to one child).
  std::vector<GameState> stack{g.root()};
  std::array<int64_t, 4> actions_sum{};
  while (!stack.empty()) {
    GameState s = stack.back();
    stack.pop_back();
    if (s.kind == NodeKind::kDecision) {
      ++c.decisions[size_t(s.street)];
      const auto acts = g.actions(s);
      actions_sum[size_t(s.street)] += int64_t(acts.size());
      for (const auto& a : acts) stack.push_back(g.apply(s, a));
    } else if (s.kind == NodeKind::kChance) {
      // any live card: the template is the same for every card
      for (int card = 0; card < 52; ++card)
        if (std::find(s.board.begin(), s.board.end(), card) == s.board.end()) {
          stack.push_back(g.deal(s, card));
          break;
        }
    }
  }
  // Boards per street with (or without) isomorphism.
  const auto& b0 = g.spot().board;
  std::vector<std::vector<int>> level{b0};
  const size_t first = size_t(b0.size() == 3 ? Street::kFlop : b0.size() == 4 ? Street::kTurn : Street::kRiver);
  c.boards[first] = 1;
  for (size_t st = first + 1; st <= size_t(Street::kRiver); ++st) {
    std::vector<std::vector<int>> next;
    for (const auto& b : level)
      for (int card = 0; card < 52; ++card) {
        if (std::find(b.begin(), b.end(), card) != b.end()) continue;
        if (iso && g.representative(b, card) != card) continue;
        auto nb = b;
        nb.push_back(card);
        next.push_back(std::move(nb));
      }
    c.boards[st] = int64_t(next.size());
    level = std::move(next);
  }
  int64_t hands = 0;
  for (int s = 0; s < 2; ++s)
    for (float w : g.spot().weights[s]) hands += w > 0;
  for (size_t st = 0; st < 4; ++st)
    c.bytes += uint64_t(actions_sum[st] * c.boards[st] * (hands / 2) * 4 * 3);  // regrets, cum., scratch
  return c;
}

}  // namespace gs::api::stub
