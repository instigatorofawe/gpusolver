#include "app/spot_setup.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/pk_range.hpp"
#include "app/preflop.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using Json = nlohmann::json;
using K = FieldKind;

namespace {

constexpr std::array<FieldSpec, kNumSetupFields> kFields = {{
    {"range.oop", "OOP Range", K::kRange},                  // 0
    {"range.ip", "IP Range", K::kRange},                    // 1
    {"board", "Board", K::kBoard},                          // 2
    {"pot", "Pot", K::kChips},                              // 3
    {"stack.oop", "OOP Stack", K::kChips},                  // 4
    {"stack.ip", "IP Stack", K::kChips},                    // 5
    {"bb", "Big Blind", K::kChips},                         // 6
    {"rake.pct", "Rake %", K::kPercent},                    // 7
    {"rake.cap", "Rake Cap", K::kOptChips},                 // 8
    {"size.flop.oop.bet", "Flop OOP Bet Sizes", K::kBetSizes},        // 9
    {"size.flop.ip.bet", "Flop IP Bet Sizes", K::kBetSizes},          // 10
    {"size.flop.oop.raise", "Flop OOP Raise Sizes", K::kRaiseSizes},  // 11
    {"size.flop.ip.raise", "Flop IP Raise Sizes", K::kRaiseSizes},    // 12
    {"size.turn.oop.bet", "Turn OOP Bet Sizes", K::kBetSizes},        // 13
    {"size.turn.ip.bet", "Turn IP Bet Sizes", K::kBetSizes},          // 14
    {"size.turn.oop.raise", "Turn OOP Raise Sizes", K::kRaiseSizes},  // 15
    {"size.turn.ip.raise", "Turn IP Raise Sizes", K::kRaiseSizes},    // 16
    {"size.turn.donk", "Turn Donk Sizes", K::kDonkSizes},             // 17
    {"size.river.oop.bet", "River OOP Bet Sizes", K::kBetSizes},      // 18
    {"size.river.ip.bet", "River IP Bet Sizes", K::kBetSizes},        // 19
    {"size.river.oop.raise", "River OOP Raise Sizes", K::kRaiseSizes},  // 20
    {"size.river.ip.raise", "River IP Raise Sizes", K::kRaiseSizes},    // 21
    {"size.river.donk", "River Donk Sizes", K::kDonkSizes},             // 22
    {"opt.allin_threshold", "All-in Threshold", K::kOptPercent},        // 23
    {"opt.add_allin_max_pot", "Add All-in Limit", K::kOptNumber},       // 24
    {"opt.merging", "Merging", K::kNumber},                             // 25
    {"opt.raise_cap.flop", "Flop Raise Cap", K::kCount},                // 26
    {"opt.raise_cap.turn", "Turn Raise Cap", K::kCount},                // 27
    {"opt.raise_cap.river", "River Raise Cap", K::kCount},              // 28
    {"opt.add_allin_spr", "Add All-in SPR", K::kNumber},                // 29
    {"opt.force_allin_spr", "Force All-in SPR", K::kNumber},            // 30
    {"opt.min_bet", "Min Bet", K::kOptChips},                           // 31
    {"opt.one_size.bet", "One Bet Size After a Raise", K::kBetSizes},   // 32
    {"opt.one_size.raise", "One Raise Size After a Raise", K::kRaiseSizes},  // 33
    {"calc.threads", "Threads", K::kThreads},                           // 34
    {"calc.accuracy", "Accuracy", K::kAccuracy},                        // 35
    {"calc.max_iter", "Max Iterations", K::kIterations},                // 36
    // L3 (Pio-familiar tree tab): one effective stack, the betting cap as bets per street, merging in %, and
    // the stop-after-seconds target.
    {"stack.eff", "Effective Stacks", K::kChips},                       // 37
    {"opt.bets.flop", "Flop Betting Cap", K::kBets},                    // 38
    {"opt.bets.turn", "Turn Betting Cap", K::kBets},                    // 39
    {"opt.bets.river", "River Betting Cap", K::kBets},                  // 40
    {"opt.merging_pct", "Merging Threshold", K::kNumber},               // 41
    {"calc.max_seconds", "Stop After Seconds", K::kSeconds},            // 42
}};

constexpr std::array<std::string_view, 3> kStreets = {"flop", "turn", "river"};

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

int street_index(std::string_view s) {
  for (size_t i = 0; i < kStreets.size(); ++i)
    if (kStreets[i] == s) return int(i);
  return -1;
}

// "size.<street>.<oop|ip|donk>[.<bet|raise>]"
struct SizeRef {
  int street = -1;
  int seat = -1;  // 0 OOP, 1 IP, -1 donk
  bool raise = false;
  bool donk = false;
};
std::optional<SizeRef> size_ref(std::string_view id) {
  if (!id.starts_with("size.")) return std::nullopt;
  std::string_view rest = id.substr(5);
  const size_t a = rest.find('.');
  if (a == std::string_view::npos) return std::nullopt;
  SizeRef r;
  r.street = street_index(rest.substr(0, a));
  rest = rest.substr(a + 1);
  if (r.street < 0) return std::nullopt;
  if (rest == "donk") {
    if (r.street == 0) return std::nullopt;
    r.donk = true;
    return r;
  }
  const size_t b = rest.find('.');
  if (b == std::string_view::npos) return std::nullopt;
  const std::string_view seat = rest.substr(0, b), kind = rest.substr(b + 1);
  r.seat = seat == "oop" ? 0 : seat == "ip" ? 1 : -1;
  if (r.seat < 0 || (kind != "bet" && kind != "raise")) return std::nullopt;
  r.raise = kind == "raise";
  return r;
}

// "opt.add_allin.<street>.<oop|ip>" -> {street, seat}; "opt.dont_3bet.<street>" -> {street, 1}.
std::optional<std::pair<int, int>> box_flag(std::string_view id) {
  if (id.starts_with("opt.add_allin.")) {
    const std::string_view rest = id.substr(14);
    const size_t d = rest.find('.');
    if (d == std::string_view::npos) return std::nullopt;
    const int st = street_index(rest.substr(0, d));
    const std::string_view seat = rest.substr(d + 1);
    if (st < 0 || (seat != "oop" && seat != "ip")) return std::nullopt;
    return std::pair{st, seat == "oop" ? 0 : 1};
  }
  if (id.starts_with("opt.dont_3bet.")) {
    const int st = street_index(id.substr(14));
    if (st < 0) return std::nullopt;
    return std::pair{st, 1};
  }
  return std::nullopt;
}

// A percentage shown for a stored fraction (merging 0.1 -> "10"), rounded off binary noise.
std::string percent_text(double fraction) {
  const double v = std::round(fraction * 100.0 * 1e9) / 1e9;
  return format_number(v);
}

// UA5: the cap a postflop spot's solve uses (spot.cpp's postflop_tier_cap): with cap_tiers by players who saw the
// flop, the last tier whose players_gte is at most the spot's seats (all of them saw it) replaces `cap`. Tiers by
// players dealt in are refused by the check, so `cap` is shown for them.
Json effective_rake_cap(const Json& rake, size_t seats) {
  Json cap = rake.value("cap", Json());
  const auto ct = rake.find("cap_tiers");
  if (ct == rake.end() || !ct->is_object() || ct->value("by", std::string()) != "saw_flop") return cap;
  const auto tiers = ct->find("tiers");
  if (tiers == ct->end() || !tiers->is_array()) return cap;
  for (const Json& t : *tiers) {
    if (!t.is_object()) continue;
    const Json g = t.value("players_gte", Json());
    if (g.is_number() && g.get<double>() <= double(seats) && t.contains("cap")) cap = t["cap"];
  }
  return cap;
}

std::string json_number_text(const Json& v) {
  if (v.is_number_integer() || v.is_number_unsigned()) return std::to_string(v.get<int64_t>());
  if (v.is_number_float()) return format_number(v.get<double>());
  return "";
}

Json number_json(double v) {
  if (std::isfinite(v) && std::fabs(v) < 9e15 && v == std::floor(v)) return Json(int64_t(v));
  return Json(v);
}

// The span of size-list element `pos` (up to the next comma).
std::pair<int32_t, int32_t> element_span(std::string_view text, int32_t pos) {
  if (pos < 0 || size_t(pos) > text.size()) return {-1, 0};
  size_t end = text.find(',', size_t(pos));
  if (end == std::string_view::npos) end = text.size();
  return {pos, int32_t(end - size_t(pos))};
}

}  // namespace

const std::array<FieldSpec, kNumSetupFields>& setup_fields() { return kFields; }

int field_index(std::string_view id) {
  for (size_t i = 0; i < kFields.size(); ++i)
    if (kFields[i].id == id) return int(i);
  return -1;
}

const FieldSpec* find_field(std::string_view id) {
  const int i = field_index(id);
  return i < 0 ? nullptr : &kFields[size_t(i)];
}

bool is_calc_field(std::string_view id) { return id.starts_with("calc."); }

std::string format_number(double v) {
  if (!std::isfinite(v)) return "";
  if (std::fabs(v) < 9e15 && v == std::floor(v)) return std::to_string(int64_t(v));
  char buf[64];
  for (int p = 1; p <= 17; ++p) {  // the shortest text that reads back as v
    std::snprintf(buf, sizeof buf, "%.*g", p, v);
    if (std::strtod(buf, nullptr) == v) break;
  }
  return buf;
}

std::optional<double> parse_number(std::string_view text, bool* empty) {
  const std::string t = trim(text);
  if (empty) *empty = t.empty() || t == "-";
  if (t.empty() || t == "-") return std::nullopt;
  double v = 0;
  const char* b = t.data();
  const char* e = t.data() + t.size();
  if (*b == '+') ++b;
  const auto r = std::from_chars(b, e, v);
  if (r.ec != std::errc() || r.ptr != e || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::optional<std::vector<int32_t>> parse_board_text(std::string_view text, std::string* error) {
  std::string compact;
  for (char c : text)
    if (!std::isspace(static_cast<unsigned char>(c)) && c != ',' && c != '-') compact += c;
  std::vector<int32_t> cards;
  size_t i = 0;
  while (i < compact.size()) {
    // "10d" is accepted (parse_card), otherwise two characters per card.
    const size_t n = (compact.size() - i >= 3 && compact[i] == '1' && compact[i + 1] == '0') ? 3 : 2;
    if (i + n > compact.size()) {
      if (error) *error = "incomplete card '" + compact.substr(i) + "'";
      return std::nullopt;
    }
    const auto c = parse_card(std::string_view(compact).substr(i, n));
    if (!c) {
      if (error) *error = "not a card: '" + compact.substr(i, n) + "'";
      return std::nullopt;
    }
    if (std::find(cards.begin(), cards.end(), *c) != cards.end()) {
      if (error) *error = "duplicate card " + card_name(*c);
      return std::nullopt;
    }
    cards.push_back(*c);
    i += n;
  }
  if (!cards.empty() && (cards.size() < 3 || cards.size() > 5)) {
    if (error) *error = "a board has 3 (flop), 4 (turn) or 5 (river) cards, not " + std::to_string(cards.size());
    return std::nullopt;
  }
  return cards;
}

std::string format_board(std::span<const int32_t> cards) {
  std::string s;
  for (int32_t c : cards) s += card_name(c);
  return s;
}

std::pair<int32_t, int32_t> range_error_span(std::string_view text, std::string_view message) {
  const size_t q = message.find('\'');
  if (q == std::string_view::npos) return {-1, 0};
  const size_t q2 = message.find('\'', q + 1);
  if (q2 == std::string_view::npos || q2 == q + 1) return {-1, 0};
  const std::string_view token = message.substr(q + 1, q2 - q - 1);
  // The token as the parser saw it may differ in spacing or case; find it case-insensitively.
  auto lower = [](std::string_view s) {
    std::string r(s);
    for (auto& c : r) c = char(std::tolower(static_cast<unsigned char>(c)));
    return r;
  };
  const std::string lt = lower(text), lk = lower(token);
  const size_t at = lt.find(lk);
  if (at == std::string::npos) return {-1, 0};
  return {int32_t(at), int32_t(token.size())};
}

std::string normalize_suit_symbols(std::string_view text, bool* converted) {
  if (converted) *converted = false;
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    // 3-byte UTF-8 suit symbols: ♠ U+2660 (E2 99 A0), ♡ U+2661 (A1), ♢ U+2662 (A2), ♣ U+2663 (A3),
    // ♤ U+2664 (A4), ♥ U+2665 (A5), ♦ U+2666 (A6), ♧ U+2667 (A7).
    if (i + 2 < text.size() && static_cast<unsigned char>(text[i]) == 0xE2 &&
        static_cast<unsigned char>(text[i + 1]) == 0x99) {
      const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
      char sub = 0;
      if (b2 == 0xA0 || b2 == 0xA4) sub = 's';
      else if (b2 == 0xA1 || b2 == 0xA5) sub = 'h';
      else if (b2 == 0xA2 || b2 == 0xA6) sub = 'd';
      else if (b2 == 0xA3 || b2 == 0xA7) sub = 'c';
      if (sub != 0) {
        out.push_back(sub);
        if (converted) *converted = true;
        i += 3;
        continue;
      }
    }
    out.push_back(text[i++]);
  }
  return out;
}

size_t byte_to_char_offset(std::string_view utf8, size_t byte_offset) {
  const size_t n = std::min(byte_offset, utf8.size());
  size_t chars = 0;
  for (size_t i = 0; i < n; ++i)
    if ((static_cast<unsigned char>(utf8[i]) & 0xC0) != 0x80) ++chars;
  return chars;
}

std::pair<std::string, std::string> error_span_strings(std::string_view text, int32_t error_pos, int32_t error_len) {
  if (error_pos < 0 || error_len <= 0 || size_t(error_pos) >= text.size()) return {{}, {}};
  size_t start = size_t(error_pos);
  while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) --start;
  size_t end = std::min(text.size(), start + size_t(error_len));
  while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
  if (end <= start) return {{}, {}};
  return {std::string(text.substr(0, start)), std::string(text.substr(start, end - start))};
}

std::string edit_label(std::string_view field) {
  if (const FieldSpec* f = find_field(field)) return "Edit " + std::string(f->label);
  if (field.starts_with("opt.add_allin")) return "Toggle Add All-in";
  if (field.starts_with("opt.dont_3bet")) return "Toggle Don't 3-bet";
  if (field == "opt.cap_limit") return "Change Cap Mode";
  if (field == "opt.force_flop") return "Change Force Flop Actions";
  if (field == "tree.syntax") return "Change Size Syntax";
  if (field == "game.variant") return "Change Game Variant";
  if (field == "game.limit") return "Change Betting Limit";
  return "Edit Setup";
}

// ---------------------------------------------------------------------------------------------------------
// SpotSetup
// ---------------------------------------------------------------------------------------------------------

struct SpotSetup::Impl {
  Json j;
  std::array<int, 2> player{0, 1};  // seats[] index of OOP, IP: gs.spot/2 lists OOP first (spot_v2.md §3)
  std::array<std::string, 2> ids;
  std::array<std::string, 2> roles{"OOP", "IP"};

  const Json& tree() const {
    static const Json kEmpty = Json::object();
    const auto it = j.find("tree");
    return it != j.end() && it->is_object() ? *it : kEmpty;
  }
  const Json& start() const {
    static const Json kEmpty = Json::object();
    const auto it = j.find("start");
    return it != j.end() && it->is_object() ? *it : kEmpty;
  }
  bool engine_syntax() const { return tree().value("syntax", std::string("pio")) == "engine"; }

  // The tree.sizes.<street> entry of `seat`, or null.
  const Json* size_entry(int street, int seat) const {
    const auto& t = tree();
    const auto s = t.find("sizes");
    if (s == t.end() || !s->is_object()) return nullptr;
    const auto a = s->find(std::string(kStreets[size_t(street)]));
    if (a == s->end() || !a->is_array()) return nullptr;
    for (const auto& e : *a)
      if (entry_is(e, seat)) return &e;
    return nullptr;
  }
  // Whether a tree.sizes entry belongs to `seat`: by seat id, or by postflop role (spot_v2.md §6).
  bool entry_is(const Json& e, int seat) const {
    if (!e.is_object()) return false;
    if (const auto r = e.find("role"); r != e.end() && r->is_string()) return *r == roles[size_t(seat & 1)];
    return e.value("seat", std::string()) == ids[size_t(seat & 1)];
  }
  std::string size_text(const SizeRef& r) const {
    if (r.donk) {
      const auto& t = tree();
      const auto s = t.find("sizes");
      if (s == t.end() || !s->is_object()) return "";
      const auto d = s->find("donk");
      if (d == s->end() || !d->is_object()) return "";
      return d->value(std::string(kStreets[size_t(r.street)]), std::string());
    }
    const Json* e = size_entry(r.street, r.seat);
    return e ? e->value(r.raise ? "raise" : "bet", std::string()) : std::string();
  }
};

namespace {

// Writes one size field into `j` (creates the street's entry for the seat when missing).
void put_size(Json& j, const std::array<std::string, 2>& ids, const SizeRef& r, const std::string& text) {
  Json& tree = j["tree"];
  if (!tree.is_object()) tree = Json::object();
  if (!tree.contains("kind")) tree["kind"] = "sizes";
  Json& sizes = tree["sizes"];
  if (!sizes.is_object()) sizes = Json::object();
  if (r.donk) {
    Json& d = sizes["donk"];
    if (!d.is_object()) d = Json::object();
    d[std::string(kStreets[size_t(r.street)])] = text;
    return;
  }
  Json& arr = sizes[std::string(kStreets[size_t(r.street)])];
  if (!arr.is_array()) arr = Json::array();
  static constexpr std::array<const char*, 2> kRoles = {"OOP", "IP"};
  for (auto& e : arr) {
    if (!e.is_object()) continue;
    const auto ro = e.find("role");
    const bool mine = ro != e.end() && ro->is_string() ? *ro == kRoles[size_t(r.seat & 1)]
                                                       : e.value("seat", std::string()) == ids[size_t(r.seat)];
    if (mine) {
      e[r.raise ? "raise" : "bet"] = text;
      return;
    }
  }
  Json e = {{"seat", ids[size_t(r.seat)]}, {"bet", ""}, {"raise", ""}};
  e[r.raise ? "raise" : "bet"] = text;
  // OOP's entry first, as the examples list them.
  if (r.seat == 0)
    arr.insert(arr.begin(), e);
  else
    arr.push_back(e);
}

// Per street (flop, turn, river) and seat (0 OOP, 1 IP): Add all-in on in that box.
using AddAllinBoxes = std::array<std::array<bool, 2>, 3>;

// Writes the boxes' Add all-in values in the canonical form the engine's normalizer writes (spot.cpp): the
// global tree.add_allin object (it holds the "only below % of the pot" limit) is the default and a street
// entry states add_allin only where its box differs. The global is created when a box is on and kept while it
// exists; with drop_unused it goes when no box is on and it holds no limit. Every street from `first` on gets
// an entry for each seat, so an override has somewhere to live.
void write_add_allin(Json& j, const std::array<std::string, 2>& ids, const AddAllinBoxes& eff, int first,
                     bool drop_unused) {
  for (int st = first; st < 3; ++st)
    for (int seat = 0; seat < 2; ++seat) {
      bool has = false;
      const Json& tr = j["tree"];
      if (tr.contains("sizes") && tr["sizes"].is_object()) {
        const auto a = tr["sizes"].find(std::string(kStreets[size_t(st)]));
        if (a != tr["sizes"].end() && a->is_array())
          for (const auto& e : *a) has = has || (e.is_object() && e.value("seat", std::string()) == ids[size_t(seat)]);
      }
      if (!has) put_size(j, ids, SizeRef{st, seat, false, false}, "");
    }
  Json& tr = j["tree"];
  bool any = false;
  for (int st = first; st < 3; ++st) any = any || eff[size_t(st)][0] || eff[size_t(st)][1];
  bool g = tr.contains("add_allin") && tr["add_allin"].is_object();
  if (any && !g) {
    tr["add_allin"] = Json{{"max_pot_pct", nullptr}};
    g = true;
  } else if (!any && g && drop_unused && tr["add_allin"].value("max_pot_pct", Json(nullptr)).is_null()) {
    tr["add_allin"] = nullptr;
    g = false;
  }
  for (int st = 0; st < 3; ++st)
    for (auto& e : tr["sizes"][std::string(kStreets[size_t(st)])]) {
      if (!e.is_object()) continue;
      const std::string sid = e.value("seat", std::string());
      const int seat = sid == ids[0] ? 0 : sid == ids[1] ? 1 : -1;
      if (seat < 0) continue;
      if (eff[size_t(st)][size_t(seat)] == g)
        e.erase("add_allin");
      else
        e["add_allin"] = eff[size_t(st)][size_t(seat)];
    }
}

FieldCheck number_check(FieldKind k, const std::string& text) {
  FieldCheck c;
  bool empty = false;
  const auto v = parse_number(text, &empty);
  const bool optional = k == K::kOptChips || k == K::kOptPercent || k == K::kOptNumber || k == K::kNumber ||
                        k == K::kCount || k == K::kThreads || k == K::kIterations || k == K::kBets ||
                        k == K::kSeconds;
  if (empty) {
    if (optional) {
      c.state = FieldState::kEmpty;
      return c;
    }
    c.state = FieldState::kError;
    c.message = "a number is required";
    return c;
  }
  if (!v) {
    c.state = FieldState::kError;
    c.message = "not a number: '" + trim(text) + "'";
    c.error_pos = 0;
    c.error_len = int32_t(text.size());
    return c;
  }
  auto fail = [&](std::string m) {
    c.state = FieldState::kError;
    c.message = std::move(m);
    c.error_pos = 0;
    c.error_len = int32_t(text.size());
  };
  const bool integral = *v == std::floor(*v);
  switch (k) {
    case K::kChips:
      if (*v <= 0) fail("must be more than 0");
      break;
    case K::kPercent:
    case K::kOptPercent:
      if (*v < 0 || *v > 100) fail("must be between 0 and 100");
      break;
    case K::kCount:
      if (*v < 0 || !integral) fail("must be a whole number, 0 or more");
      break;
    case K::kBets:  // the opening bet counts: 1 bet = no raise
      if (*v < 1 || !integral) fail("must be a whole number, 1 or more");
      else if (*v > 1001) fail("at most 1001 bets");
      break;
    case K::kThreads:  // the engine's thread count is an int32; more than kMaxThreads is a typo
      if (*v < 0 || !integral) fail("must be a whole number, 0 or more");
      else if (*v > kMaxThreads) fail("at most " + std::to_string(kMaxThreads) + " threads");
      break;
    case K::kIterations:  // gs::api::Targets::max_iterations is a uint32
      if (*v < 0 || !integral) fail("must be a whole number, 0 or more");
      else if (*v > double(kMaxIterations)) fail("at most " + std::to_string(kMaxIterations) + " iterations");
      break;
    default:
      if (*v < 0) fail("must not be negative");
      break;
  }
  return c;
}

std::pair<int32_t, int32_t> map_norm_span_to_orig(std::string_view orig, int32_t norm_pos, int32_t norm_len) {
  if (norm_pos < 0) return {-1, 0};
  const int32_t n_start = norm_pos;
  const int32_t n_end = norm_pos + std::max<int32_t>(1, norm_len);
  size_t oi = 0;
  int32_t ni = 0;
  size_t orig_start = orig.size();
  size_t orig_end = orig.size();
  auto is_suit_utf8 = [&](size_t pos) {
    if (pos + 2 >= orig.size()) return false;
    const auto b0 = static_cast<unsigned char>(orig[pos]);
    const auto b1 = static_cast<unsigned char>(orig[pos + 1]);
    const auto b2 = static_cast<unsigned char>(orig[pos + 2]);
    return b0 == 0xE2 && b1 == 0x99 && (b2 == 0xA0 || b2 == 0xA3 || b2 == 0xA5 || b2 == 0xA6);
  };
  while (oi < orig.size()) {
    if (ni == n_start && orig_start == orig.size()) orig_start = oi;
    const size_t step = is_suit_utf8(oi) ? 3u : 1u;
    oi += step;
    ++ni;
    if (ni == n_end && orig_end == orig.size()) {
      orig_end = oi;
      break;
    }
  }
  if (orig_start == orig.size()) {
    orig_start = orig.size();
    orig_end = orig.size();
  } else if (orig_end < orig_start) {
    orig_end = orig.size();
  }
  const int32_t len = std::max<int32_t>(1, int32_t(orig_end - orig_start));
  return {int32_t(orig_start), len};
}

bool is_iso_weights_obj(const Json& j) {
  return j.is_object() && j.value("encoding", std::string()) == "iso_f32_b64" &&
         j.contains("data") && j["data"].is_string() && !j["data"].get<std::string>().empty();
}

std::optional<Json> parse_iso_weights_json(const std::string& text) {
  const std::string t = trim(text);
  if (t.size() < 2 || t.front() != '{' || t.back() != '}') return std::nullopt;
  const Json j = Json::parse(t, nullptr, false);
  if (is_iso_weights_obj(j)) return j;
  return std::nullopt;
}

std::vector<uint8_t> decode_b64_bytes(std::string_view s) {
  auto val = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::vector<uint8_t> out;
  out.reserve((s.size() * 3) / 4);
  uint32_t acc = 0;
  int bits = 0;
  for (unsigned char c : s) {
    if (c == '=' || std::isspace(c)) continue;
    const int v = val(c);
    if (v < 0) return {};
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(uint8_t((acc >> bits) & 0xFFu));
    }
  }
  return out;
}

FieldCheck check_iso_weights_field(const Json& wj, const std::string& variant) {
  FieldCheck c;
  if (variant != "plo4") {
    c.state = FieldState::kError;
    c.message = "stored iso_f32_b64 weights are only supported for PLO4";
    return c;
  }
  constexpr size_t kClasses = 16432;
  const std::string data = wj.value("data", std::string());
  const auto bytes = decode_b64_bytes(data);
  if (bytes.size() != kClasses * sizeof(float)) {
    c.state = FieldState::kError;
    c.message = "stored weights must contain 16,432 float32 classes";
    return c;
  }
  size_t nonzero = 0;
  for (size_t i = 0; i < kClasses; ++i) {
    float w = 0.0f;
    std::memcpy(&w, bytes.data() + i * sizeof(float), sizeof(float));
    if (!std::isfinite(w) || w < 0.0f || w > 1.0f) {
      c.state = FieldState::kError;
      c.message = "stored weights contain out-of-range values";
      return c;
    }
    if (w > 0.0f) ++nonzero;
  }
  if (nonzero == 0) {
    c.state = FieldState::kError;
    c.message = "stored weights match no hands";
    return c;
  }
  c.summary = "Stored weights (" + NumberFormat::thousands(int64_t(nonzero)) + " classes)";
  c.tip = "Stored as exact per-class weights (16,432 PLO4 preflop classes)";
  return c;
}

}  // namespace

std::optional<SpotSetup> SpotSetup::parse(const std::string& spot_json, std::string* error) {
  auto impl = std::make_shared<Impl>();
  impl->j = Json::parse(spot_json, nullptr, false);
  if (!impl->j.is_object()) {
    if (error) *error = "the spot is not a JSON object";
    return std::nullopt;
  }
  const auto pl = impl->j.find("seats");
  if (pl == impl->j.end() || !pl->is_array() || pl->size() != 2 || !(*pl)[0].is_object() || !(*pl)[1].is_object()) {
    if (error) *error = "the spot needs exactly two seats";
    return std::nullopt;
  }
  const Json& p = *pl;
  // gs.spot/2 lists the seats in postflop action order: seats[0] is OOP, seats[1] IP (spot_v2.md §3).
  impl->player = {0, 1};
  for (int s = 0; s < 2; ++s) {
    impl->ids[size_t(s)] = p[size_t(impl->player[size_t(s)])].value("id", s == 0 ? std::string("OOP") : std::string("IP"));
  }
  SpotSetup r;
  r.impl_ = std::move(impl);
  return r;
}

std::string SpotSetup::json() const { return impl_->j.dump(); }

const std::string& SpotSetup::seat_id(int seat) const { return impl_->ids[size_t(seat & 1)]; }

std::string SpotSetup::seat_label(int seat) const { return seat_role(seat) + " (" + seat_id(seat) + ")"; }

std::string SpotSetup::seat_role(int seat) const { return impl_->roles[size_t(seat & 1)]; }

std::string SpotSetup::seat_key(int seat) { return seat == 0 ? "oop" : "ip"; }

std::span<const SetupStreet> SpotSetup::streets() {
  static constexpr std::array<SetupStreet, 3> kAll = {{{"flop", "Flop"}, {"turn", "Turn"}, {"river", "River"}}};
  return kAll;
}

std::vector<int32_t> SpotSetup::board() const {
  const auto b = parse_board_text(impl_->start().value("board", std::string()));
  return b ? *b : std::vector<int32_t>{};
}

CardMask SpotSetup::board_mask() const {
  const auto b = board();
  return gs::app::board_mask(b);
}

double SpotSetup::pot() const {
  const auto& s = impl_->start();
  const auto it = s.find("pot");
  return it != s.end() && it->is_number() ? it->get<double>() : 0.0;
}

double SpotSetup::stack(int seat) const {
  const Json& p = impl_->j["seats"][size_t(impl_->player[size_t(seat & 1)])];
  const auto it = p.find("stack");
  return it != p.end() && it->is_number() ? it->get<double>() : 0.0;
}

double SpotSetup::spr() const {
  const double eff = std::min(stack(0), stack(1));
  return pot() > 0 ? eff / pot() : 0.0;
}

double SpotSetup::big_blind() const {
  const auto g = impl_->j.find("game");
  if (g == impl_->j.end() || !g->is_object()) return 0;
  const auto it = g->find("bb");
  return it != g->end() && it->is_number() ? it->get<double>() : 0.0;
}

std::string SpotSetup::variant() const {
  const auto g = impl_->j.find("game");
  if (g == impl_->j.end() || !g->is_object()) return "nlhe";
  const auto it = g->find("variant");
  return it != g->end() && it->is_string() ? it->get<std::string>() : std::string("nlhe");
}

bool SpotSetup::is_omaha() const { return is_omaha_variant(variant()); }

std::string SpotSetup::limit() const {
  const auto g = impl_->j.find("game");
  if (g != impl_->j.end() && g->is_object()) {
    const auto it = g->find("limit");
    if (it != g->end() && it->is_string()) return it->get<std::string>();
  }
  return is_omaha() ? "pl" : "nl";
}

bool SpotSetup::is_pot_limit() const { return limit() == "pl"; }

bool SpotSetup::engine_syntax() const { return impl_->engine_syntax(); }

std::string SpotSetup::range(int seat) const {
  const Json& p = impl_->j["seats"][size_t(impl_->player[size_t(seat & 1)])];
  if (!p.is_object()) return std::string();
  if (p.contains("range_weights") && is_iso_weights_obj(p["range_weights"])) return p["range_weights"].dump();
  return p.value("range", std::string());
}

std::string SpotSetup::value(std::string_view field) const {
  const Impl& m = *impl_;
  if (field == "range.oop") return range(0);
  if (field == "range.ip") return range(1);
  if (field == "board") return m.start().value("board", std::string());
  if (field == "pot") return json_number_text(m.start().value("pot", Json()));
  if (field == "stack.oop" || field == "stack.ip") {
    const Json& p = m.j["seats"][size_t(m.player[field == "stack.oop" ? 0 : 1])];
    return json_number_text(p.value("stack", Json()));
  }
  const Json game = m.j.value("game", Json::object());
  if (field == "bb") return json_number_text(game.value("bb", Json()));
  const Json rake = game.value("rake", Json::object());
  if (field == "rake.pct") {
    const std::string t = json_number_text(rake.value("pct", Json()));
    return t.empty() ? "0" : t;
  }
  // The cap the solve uses: a tier of game.rake.cap_tiers when one applies (UA5; editing the field replaces the tiers).
  if (field == "rake.cap") {
    const auto seats = m.j.find("seats");
    return json_number_text(effective_rake_cap(rake, seats != m.j.end() && seats->is_array() ? seats->size() : 2));
  }
  if (const auto r = size_ref(field)) return m.size_text(*r);
  const Json& t = m.tree();
  if (field == "opt.allin_threshold") return json_number_text(t.value("allin_threshold_pct_stack", Json()));
  if (field == "opt.add_allin_max_pot") {
    const Json a = t.value("add_allin", Json());
    return a.is_object() ? json_number_text(a.value("max_pot_pct", Json())) : "";
  }
  if (field == "opt.merging") {
    const std::string s = json_number_text(t.value("merging", Json()));
    return s.empty() ? "0" : s;
  }
  if (field.starts_with("opt.raise_cap.")) {
    const int st = street_index(field.substr(14));
    const Json cap = t.value("raise_cap", Json());
    if (st < 0 || !cap.is_array() || size_t(st) >= cap.size()) return "";
    return json_number_text(cap[size_t(st)]);
  }
  if (field == "opt.add_allin_spr" || field == "opt.force_allin_spr") {
    const std::string s = json_number_text(t.value(field == "opt.add_allin_spr" ? "add_allin_spr" : "force_allin_spr", Json()));
    return s.empty() ? "0" : s;
  }
  if (field == "opt.min_bet") return json_number_text(t.value("min_bet", Json()));
  if (field == "stack.eff") {
    if (m.j["seats"][0].value("stack", Json()).is_null()) return "";
    return format_number(std::min(stack(0), stack(1)));
  }
  if (field.starts_with("opt.bets.")) {
    const int st = street_index(field.substr(9));
    const Json cap = t.value("raise_cap", Json());
    if (st < 0 || !cap.is_array() || size_t(st) >= cap.size() || !cap[size_t(st)].is_number()) return "";
    return std::to_string(cap[size_t(st)].get<int64_t>() + 1);
  }
  if (field == "opt.merging_pct") {
    const Json v = t.value("merging", Json());
    return v.is_number() ? percent_text(v.get<double>()) : "0";
  }
  if (field == "opt.one_size.bet" || field == "opt.one_size.raise") {
    const Json o = t.value("one_size_after_raise", Json());
    return o.is_object() ? o.value(field == "opt.one_size.bet" ? "bet" : "raise", std::string()) : "";
  }
  return "";
}

FieldCheck SpotSetup::check(std::string_view field, const std::string& text) const {
  FieldCheck c;
  const FieldSpec* spec = find_field(field);
  if (!spec) {
    c.state = FieldState::kError;
    c.message = "unknown field";
    return c;
  }
  switch (spec->kind) {
    case K::kRange: {
      if (trim(text).empty()) {
        c.state = FieldState::kError;
        c.message = "empty range";
        return c;
      }
      if (is_omaha()) {
        if (const auto wj = parse_iso_weights_json(text)) return check_iso_weights_field(*wj, variant());
        bool converted = false;
        const std::string norm_in = normalize_suit_symbols(text, &converted);
        const std::vector<int32_t> b = board();
        const gs::api::HandCount hc = gs::api::count_hands(variant(), norm_in, b);
        if (!hc.status.ok()) {
          c.state = FieldState::kError;
          c.message = hc.status.message;
          for (const auto& d : hc.diagnostics) {
            if (d.severity >= 2) {
              std::tie(c.error_pos, c.error_len) = map_norm_span_to_orig(text, d.offset, d.length);
              if (!d.message.empty()) c.message = d.message;
              break;
            }
          }
          return c;
        }
        if (hc.hands == 0) {
          c.state = FieldState::kError;
          c.message = !hc.diagnostics.empty() ? hc.diagnostics.front().message : "the range matches no hands";
          if (!hc.diagnostics.empty() && hc.diagnostics.front().length > 0) {
            std::tie(c.error_pos, c.error_len) =
                map_norm_span_to_orig(text, hc.diagnostics.front().offset, hc.diagnostics.front().length);
          }
          return c;
        }
        if (hc.live == 0) {
          c.state = FieldState::kError;
          c.message = "every hand of the range conflicts with the board";
          return c;
        }
        c.summary = NumberFormat::thousands(int64_t(hc.hands)) + " hands";
        if (!b.empty()) c.summary += " · " + NumberFormat::thousands(int64_t(hc.live)) + " live";
        if (!hc.normalized.empty()) c.tip = "Interpreted as " + hc.normalized;
        if (converted) c.tip += std::string(c.tip.empty() ? "" : "\n") + "Converted suit symbols";
        for (const auto& d : hc.diagnostics) {
          if (d.severity == 1) {
            c.state = FieldState::kWarning;
            c.message = d.message;
            break;
          }
        }
        return c;
      }
      const gs::api::RangeParse r = gs::api::parse_range(text);
      if (!r.status.ok()) {
        c.state = FieldState::kError;
        c.message = r.status.message;
        std::tie(c.error_pos, c.error_len) = range_error_span(text, r.status.message);
        return c;
      }
      c.summary = range_caption(r.weights, board_mask());
      c.tip = "Normalized: " + r.normalized;
      if (range_combos(r.weights, board_mask()) <= 0) {
        c.state = FieldState::kError;
        c.message = "every combo of the range conflicts with the board";
      }
      return c;
    }
    case K::kBoard: {
      std::string err;
      const auto b = parse_board_text(text, &err);
      if (!b) {
        c.state = FieldState::kError;
        c.message = err;
        c.error_pos = 0;
        c.error_len = int32_t(text.size());
        return c;
      }
      if (b->empty()) {
        c.state = FieldState::kError;
        c.message = "the board needs 3 to 5 cards";
        return c;
      }
      static constexpr std::array<const char*, 3> kStreet = {"flop", "turn", "river"};
      c.summary = std::string(kStreet[b->size() - 3]) + " solve";
      return c;
    }
    case K::kBetSizes:
    case K::kRaiseSizes:
    case K::kDonkSizes: {
      const std::string t = trim(text);
      if (t.empty()) {
        c.state = FieldState::kEmpty;
        c.tip = spec->kind == K::kDonkSizes ? "Empty: OOP's regular bet sizes; \"none\": no donk bet"
                                            : "No sizes: no bet (raise) here";
        return c;
      }
      if (spec->kind == K::kDonkSizes && t == "none") {
        c.summary = "no donk bet";
        return c;
      }
      const bool raise = spec->kind == K::kRaiseSizes;
      const bool pio = !engine_syntax();
      const gs::api::SizeParse p = gs::api::parse_sizes(text, raise, pio);
      if (!p.status.ok()) {
        c.state = FieldState::kError;
        c.message = p.status.message;
        std::tie(c.error_pos, c.error_len) = element_span(text, p.error_pos);
        return c;
      }
      c.tip = "Engine form: " + p.normalized;
      if (pio && raise && t.find('c') != std::string::npos)
        c.tip += "\nOn a raise, Nc means N chips added over the call";
      if (pio)
        c.tip += is_pot_limit()
                     ? "\nSizes: 75% or 75 = 75% of the pot, pot = 100%, max / a = pot-limit maximum, 20c = 20 chips"
                     : "\nSizes: 33 = 33% of the pot, 20c = 20 chips, 3x = three times the bet, e = geometric, a = all-in";
      return c;
    }
    case K::kAccuracy: {
      c = number_check(spec->kind, text);
      if (c.state == FieldState::kOk) {
        const double v = *parse_number(text);
        c.summary = v > 0 ? "= " + NumberFormat::fixed(v / 100.0 * pot(), 2) + " chips" : "no accuracy stop";
      }
      return c;
    }
    default:
      c = number_check(spec->kind, text);
      if (c.state != FieldState::kError) {
        if (field == "pot" || field == "stack.oop" || field == "stack.ip") {
          if (const auto v = parse_number(text); v && big_blind() > 0)
            c.summary = NumberFormat::fixed(*v / big_blind(), 1) + " bb";
        }
        if (field == "opt.raise_cap.flop" || field == "opt.raise_cap.turn" || field == "opt.raise_cap.river")
          if (c.state == FieldState::kEmpty) c.summary = "no cap";
        if (field == "stack.eff") {
          if (const auto v = parse_number(text); v && big_blind() > 0)
            c.summary = NumberFormat::fixed(*v / big_blind(), 1) + " bb";
          if (stacks_differ())
            c.summary += std::string(c.summary.empty() ? "" : "; ") + "the seats' stacks differ (More)";
          c.tip = "One stack for every seat; per-seat stacks are under More (iSolver)";
        }
        if (field.starts_with("opt.bets.")) {
          c.tip = "Bets allowed on this street, the opening bet included (2 = bet and one raise); empty = no "
                  "limit. Stored as a raise cap of one less";
          if (c.state == FieldState::kEmpty) c.summary = "no cap";
        }
        if (field == "opt.merging_pct")
          c.tip = "Sizes closer together than this share of the pot are merged into the larger one (0 = off)";
        if (field == "calc.max_seconds" && c.state == FieldState::kEmpty) c.summary = "no time limit";
      }
      return c;
  }
}

FieldCheck SpotSetup::check_fast(std::string_view field, const std::string& text) const {
  const FieldSpec* spec = find_field(field);
  if (!spec || spec->kind != K::kRange || !is_omaha()) return check(field, text);
  FieldCheck c;
  if (trim(text).empty()) {
    c.state = FieldState::kError;
    c.message = "empty range";
    return c;
  }
  if (const auto wj = parse_iso_weights_json(text)) return check_iso_weights_field(*wj, variant());
  bool converted = false;
  const std::string norm_in = normalize_suit_symbols(text, &converted);
  if (const size_t brace = norm_in.find('}'); brace != std::string::npos) {
    c.state = FieldState::kError;
    c.message = "unexpected '}' in range expression";
    std::tie(c.error_pos, c.error_len) = map_norm_span_to_orig(text, int32_t(brace), 1);
    return c;
  }
  const gs::api::HandFilterCheck chk = gs::api::check_hand_filter(variant(), "{" + norm_in + "}");
  if (!chk.status.ok()) {
    c.state = FieldState::kError;
    c.message = chk.status.message;
    for (const auto& d : chk.diagnostics) {
      if (d.severity >= 2) {
        const int32_t adj_pos = std::max<int32_t>(0, d.offset - 1);
        std::tie(c.error_pos, c.error_len) = map_norm_span_to_orig(text, adj_pos, std::max<int32_t>(1, d.length));
        if (!d.message.empty()) c.message = d.message;
        break;
      }
    }
    return c;
  }
  if (!chk.normalized.empty()) {
    std::string n = chk.normalized;
    if (n.size() >= 2 && n.front() == '{' && n.back() == '}') n = n.substr(1, n.size() - 2);
    if (!n.empty()) c.tip = "Interpreted as " + n;
  }
  if (converted) c.tip += std::string(c.tip.empty() ? "" : "\n") + "Converted suit symbols";
  for (const auto& d : chk.diagnostics) {
    if (d.severity == 1) {
      c.state = FieldState::kWarning;
      c.message = d.message;
      break;
    }
  }
  return c;
}

std::optional<std::string> SpotSetup::apply_fast(std::string_view field, const std::string& text, bool same_sizes,
                                                 FieldCheck* check_out) const {
  if (!is_omaha() || (field != "range.oop" && field != "range.ip")) return apply(field, text, same_sizes, check_out);
  FieldCheck c = check_fast(field, text);
  if (check_out) *check_out = c;
  if (!c.ok()) return std::nullopt;
  Json j = impl_->j;
  Json& seat_obj = j["seats"][size_t(impl_->player[field == "range.oop" ? 0 : 1])];
  if (const auto wj = parse_iso_weights_json(text)) {
    seat_obj["range_weights"] = *wj;
    seat_obj.erase("range");
  } else {
    seat_obj["range"] = normalize_suit_symbols(trim(text));
    seat_obj.erase("range_weights");
  }
  return j.dump();
}

std::optional<std::string> SpotSetup::apply(std::string_view field, const std::string& text, bool same_sizes,
                                            FieldCheck* check_out) const {
  FieldCheck c = check(field, text);
  if (check_out) *check_out = c;
  if (!c.ok() || is_calc_field(field)) return std::nullopt;
  Json j = impl_->j;
  const Impl& m = *impl_;
  const std::string t = trim(text);
  bool empty = false;
  const auto num = parse_number(text, &empty);
  auto tree = [&]() -> Json& {
    Json& tr = j["tree"];
    if (!tr.is_object()) tr = Json{{"kind", "sizes"}, {"sizes", Json::object()}};
    return tr;
  };
  if (field == "range.oop" || field == "range.ip") {
    Json& seat_obj = j["seats"][size_t(m.player[field == "range.oop" ? 0 : 1])];
    if (is_omaha()) {
      if (const auto wj = parse_iso_weights_json(text)) {
        seat_obj["range_weights"] = *wj;
        seat_obj.erase("range");
      } else {
        seat_obj["range"] = normalize_suit_symbols(t);
        seat_obj.erase("range_weights");
      }
    } else {
      seat_obj["range"] = t;
      seat_obj.erase("range_weights");
    }
  } else if (field == "board") {
    const auto b = parse_board_text(text);
    Json& s = j["start"];
    if (!s.is_object()) s = Json::object();
    s["board"] = format_board(*b);
    static constexpr std::array<const char*, 3> kStreet = {"flop", "turn", "river"};
    s["street"] = kStreet[b->size() - 3];
  } else if (field == "pot") {
    Json& s = j["start"];
    if (!s.is_object()) s = Json::object();
    const double before = pot();
    s["pot"] = number_json(*num);
    // Equal committed shares (the examples' seats[].committed: pot / 2 each) follow the pot; other splits
    // (dead money) stay as they are.
    Json& seats = j["seats"];
    if (seats.is_array() && seats.size() == 2) {
      bool equal_halves = true;
      for (const auto& x : seats) {
        const auto c = x.find("committed");
        equal_halves &= c != x.end() && c->is_number() && std::fabs(c->get<double>() - before / 2) < 1e-9;
      }
      if (equal_halves)
        for (auto& x : seats) x["committed"] = number_json(*num / 2);
    }
  } else if (field == "stack.oop" || field == "stack.ip") {
    j["seats"][size_t(m.player[field == "stack.oop" ? 0 : 1])]["stack"] = number_json(*num);
  } else if (field == "stack.eff") {
    for (auto& p : j["seats"]) p["stack"] = number_json(*num);
  } else if (field.starts_with("opt.bets.")) {
    const int st = street_index(field.substr(9));
    Json& cap = tree()["raise_cap"];
    if (!cap.is_array() || cap.size() != 3) cap = Json::array({nullptr, nullptr, nullptr});
    cap[size_t(st)] = empty ? Json(nullptr) : Json(int64_t(*num) - 1);
    if (cap[0].is_null() && cap[1].is_null() && cap[2].is_null()) cap = nullptr;
  } else if (field == "opt.merging_pct") {
    tree()["merging"] = empty ? Json(0) : number_json(std::round(*num / 100.0 * 1e12) / 1e12);
  } else if (field == "bb") {
    j["game"]["bb"] = number_json(*num);
  } else if (field == "rake.pct" || field == "rake.cap") {
    Json& rake = j["game"]["rake"];
    if (!rake.is_object()) rake = Json{{"pct", 0}, {"cap", nullptr}};
    if (field == "rake.pct") {
      rake["pct"] = number_json(*num);
    } else {
      // The field shows the cap the solve uses (a tier's, with cap_tiers): an edit makes it the one cap.
      rake["cap"] = empty ? Json(nullptr) : number_json(*num);
      rake.erase("cap_tiers");
    }
  } else if (const auto r = size_ref(field)) {
    put_size(j, m.ids, *r, t);
    if (same_sizes && !r->donk) {
      SizeRef o = *r;
      o.seat = 1 - r->seat;
      put_size(j, m.ids, o, t);
    }
  } else if (field == "opt.allin_threshold") {
    tree()["allin_threshold_pct_stack"] = empty ? Json(nullptr) : number_json(*num);
  } else if (field == "opt.add_allin_max_pot") {
    // The limit lives in the global add_allin object; creating that object must not turn any box on, so the
    // boxes' effective values are written back canonically around it.
    const AddAllinBoxes eff = add_allin_boxes();
    Json& a = tree()["add_allin"];
    if (!a.is_object()) a = Json{{"max_pot_pct", nullptr}};
    a["max_pot_pct"] = empty ? Json(nullptr) : number_json(*num);
    write_add_allin(j, m.ids, eff, start_street(), /*drop_unused=*/true);
  } else if (field == "opt.merging") {
    tree()["merging"] = empty ? Json(0) : number_json(*num);
  } else if (field.starts_with("opt.raise_cap.")) {
    const int st = street_index(field.substr(14));
    Json& cap = tree()["raise_cap"];
    if (!cap.is_array() || cap.size() != 3) cap = Json::array({nullptr, nullptr, nullptr});
    cap[size_t(st)] = empty ? Json(nullptr) : number_json(*num);
    if (cap[0].is_null() && cap[1].is_null() && cap[2].is_null()) cap = nullptr;
  } else if (field == "opt.add_allin_spr") {
    tree()["add_allin_spr"] = empty ? Json(0) : number_json(*num);
  } else if (field == "opt.force_allin_spr") {
    tree()["force_allin_spr"] = empty ? Json(0) : number_json(*num);
  } else if (field == "opt.min_bet") {
    tree()["min_bet"] = empty ? Json(nullptr) : number_json(*num);
  } else if (field == "opt.one_size.bet" || field == "opt.one_size.raise") {
    Json& o = tree()["one_size_after_raise"];
    if (!o.is_object()) o = Json{{"bet", ""}, {"raise", ""}};
    o[field == "opt.one_size.bet" ? "bet" : "raise"] = t;
    if (o.value("bet", std::string()).empty() && o.value("raise", std::string()).empty()) o = nullptr;
  } else {
    return std::nullopt;
  }
  return j.dump();
}

int SpotSetup::start_street() const {
  const size_t n = board().size();
  return n >= 3 && n <= 5 ? int(n) - 3 : 0;
}

bool SpotSetup::stacks_differ() const { return stack(0) != stack(1); }

std::array<std::array<bool, 2>, 3> SpotSetup::add_allin_boxes() const {
  std::array<std::array<bool, 2>, 3> eff{};
  for (int st = 0; st < 3; ++st)
    for (int seat = 0; seat < 2; ++seat)
      eff[size_t(st)][size_t(seat)] = flag("opt.add_allin." + std::string(kStreets[size_t(st)]) + (seat ? ".ip" : ".oop"));
  return eff;
}

bool SpotSetup::flag(std::string_view id) const {
  const Json& t = impl_->tree();
  if (const auto b = box_flag(id)) {
    const Json* e = impl_->size_entry(b->first, b->second);
    const bool is_add = id.starts_with("opt.add_allin.");
    const char* key = is_add ? "add_allin" : "dont_3bet";
    if (e && e->contains(key) && (*e)[key].is_boolean()) return (*e)[key].get<bool>();
    return is_add ? t.contains("add_allin") && t["add_allin"].is_object() : t.value("dont_3bet", false);
  }
  if (id == "opt.add_allin") return t.contains("add_allin") && t["add_allin"].is_object();
  if (id == "opt.dont_3bet") return t.value("dont_3bet", false);
  if (id == "opt.cap_limit") return t.value("cap_mode", std::string("nl")) == "limit";
  return false;
}

std::optional<std::string> SpotSetup::set_flag(std::string_view id, bool on) const {
  Json j = impl_->j;
  Json& t = j["tree"];
  if (!t.is_object()) return std::nullopt;
  if (const auto b = box_flag(id)) {
    // The effective values of every box, this one changed, written back canonically.
    const bool is_add = id.starts_with("opt.add_allin.");
    if (is_add) {
      AddAllinBoxes eff = add_allin_boxes();
      eff[size_t(b->first)][size_t(b->second)] = on;
      write_add_allin(j, impl_->ids, eff, start_street(), /*drop_unused=*/false);
      return j.dump();
    }
    std::array<bool, 3> eff{};
    for (int st = 0; st < 3; ++st) eff[size_t(st)] = flag("opt.dont_3bet." + std::string(kStreets[size_t(st)]));
    eff[size_t(b->first)] = on;
    const int first = start_street();
    Json& sizes = t["sizes"];
    if (!sizes.is_object()) sizes = Json::object();
    // A street the tree has gets an entry for each seat, so an override has somewhere to live.
    for (int st = first; st < 3; ++st)
      for (int seat = 0; seat < 2; ++seat)
        if (!SpotSetup::parse(j.dump())->impl_->size_entry(st, seat)) {
          SizeRef r{st, seat, false, false};
          put_size(j, impl_->ids, r, "");
        }
    Json& tr = j["tree"];
    bool all = true;
    for (int st = first; st < 3; ++st) all = all && eff[size_t(st)];
    tr["dont_3bet"] = all;
    for (int st = 0; st < 3; ++st)
      for (auto& e : tr["sizes"][std::string(kStreets[size_t(st)])]) {
        if (!e.is_object()) continue;
        e.erase("dont_3bet");
        if (!all && e.value("seat", std::string()) == impl_->ids[1] && eff[size_t(st)]) e["dont_3bet"] = true;
      }
    return j.dump();
  }
  if (id == "opt.add_allin") {
    if (on == flag(id)) return j.dump();
    t["add_allin"] = on ? Json{{"max_pot_pct", nullptr}} : Json(nullptr);
  } else if (id == "opt.dont_3bet") {
    t["dont_3bet"] = on;
  } else if (id == "opt.cap_limit") {
    // PL3: "nl" is refused under pot-limit; its "no cap at call" spelling is "max".
    t["cap_mode"] = on ? "limit" : (is_pot_limit() ? "max" : "nl");
  } else {
    return std::nullopt;
  }
  return j.dump();
}

std::string SpotSetup::choice(std::string_view id) const {
  if (id == "game.variant") return variant();
  if (id == "game.limit") return limit();
  const Json& t = impl_->tree();
  if (id == "opt.force_flop") return t.value("force_flop", std::string("none"));
  if (id == "tree.syntax") return t.value("syntax", std::string("pio"));
  return "";
}

std::optional<std::string> SpotSetup::set_choice(std::string_view id, std::string_view v) const {
  Json j = impl_->j;
  if (id == "game.variant") {
    // PL7a (plo_ui.md §3.2, D-12): hold'em <-> Omaha never switches in setup (that is File ▸ New).
    if (v != "nlhe" && v != "plo4" && v != "plo5" && v != "plo6") return std::nullopt;
    if (is_omaha_variant(v) != is_omaha()) return std::nullopt;
    Json& g = j["game"];
    if (!g.is_object()) g = Json::object();
    g["variant"] = std::string(v);
    return j.dump();
  }
  if (id == "game.limit") {
    if (v != "nl" && v != "pl") return std::nullopt;
    Json& g = j["game"];
    if (!g.is_object()) g = Json::object();
    g["limit"] = std::string(v);
    if (j.contains("tree") && j["tree"].is_object()) {
      Json& tr = j["tree"];
      const std::string cm = tr.value("cap_mode", std::string());
      if (v == "pl" && cm == "nl") tr["cap_mode"] = "max";
      if (v == "nl" && cm == "max") tr["cap_mode"] = "nl";
    }
    return j.dump();
  }
  Json& t = j["tree"];
  if (!t.is_object()) return std::nullopt;
  if (id == "opt.force_flop") {
    if (v != "none" && v != "oop_bet" && v != "oop_check_ip_bet") return std::nullopt;
    t["force_flop"] = std::string(v);
  } else if (id == "tree.syntax") {
    if (v != "pio" && v != "engine") return std::nullopt;
    t["syntax"] = std::string(v);
  } else {
    return std::nullopt;
  }
  return j.dump();
}

std::optional<std::string> SpotSetup::swap_ranges() const {
  Json j = impl_->j;
  Json& sa = j["seats"][size_t(impl_->player[0])];
  Json& sb = j["seats"][size_t(impl_->player[1])];
  const bool a_has_r = sa.contains("range"), b_has_r = sb.contains("range");
  const bool a_has_w = sa.contains("range_weights"), b_has_w = sb.contains("range_weights");
  Json ra = a_has_r ? sa["range"] : Json();
  Json rb = b_has_r ? sb["range"] : Json();
  Json wa = a_has_w ? sa["range_weights"] : Json();
  Json wb = b_has_w ? sb["range_weights"] : Json();
  if (b_has_r) sa["range"] = std::move(rb); else sa.erase("range");
  if (a_has_r) sb["range"] = std::move(ra); else sb.erase("range");
  if (b_has_w) sa["range_weights"] = std::move(wb); else sa.erase("range_weights");
  if (a_has_w) sb["range_weights"] = std::move(wa); else sb.erase("range_weights");
  return j.dump();
}

std::optional<std::string> SpotSetup::with_range(int seat, const std::string& text) const {
  Json j = impl_->j;
  Json& seat_obj = j["seats"][size_t(impl_->player[size_t(seat & 1)])];
  if (is_omaha()) {
    if (const auto wj = parse_iso_weights_json(text)) {
      seat_obj["range_weights"] = *wj;
      seat_obj.erase("range");
      return j.dump();
    }
  }
  seat_obj["range"] = is_omaha() ? normalize_suit_symbols(trim(text)) : trim(text);
  seat_obj.erase("range_weights");
  return j.dump();
}

std::optional<std::string> SpotSetup::copy_sizes(int from) const {
  Json j = impl_->j;
  for (int st = 0; st < 3; ++st)
    for (bool raise : {false, true}) {
      SizeRef src{st, from, raise, false}, dst{st, 1 - from, raise, false};
      put_size(j, impl_->ids, dst, impl_->size_text(src));
    }
  return j.dump();
}

bool SpotSetup::sizes_equal() const {
  for (int st = 0; st < 3; ++st)
    for (bool raise : {false, true})
      if (impl_->size_text({st, 0, raise, false}) != impl_->size_text({st, 1, raise, false})) return false;
  return true;
}

std::optional<std::string> SpotSetup::clear_sizes() const {
  Json j = impl_->j;
  for (int st = 0; st < 3; ++st) {
    for (int seat = 0; seat < 2; ++seat)
      for (bool raise : {false, true})
        if (impl_->size_entry(st, seat)) put_size(j, impl_->ids, SizeRef{st, seat, raise, false}, "");
    if (st > 0 && !impl_->size_text(SizeRef{st, -1, false, true}).empty())
      put_size(j, impl_->ids, SizeRef{st, -1, false, true}, "");
  }
  return j.dump();
}

std::optional<std::string> SpotSetup::with_tree_of(const SpotSetup& other) const {
  const auto it = other.impl_->j.find("tree");
  if (it == other.impl_->j.end() || !it->is_object()) return std::nullopt;
  Json t = *it;
  auto map_seat = [&](Json& holder) {
    if (!holder.is_object() || !holder.contains("seat") || !holder["seat"].is_string()) return;
    const std::string sid = holder["seat"].get<std::string>();
    for (int s = 0; s < 2; ++s)
      if (sid == other.seat_id(s)) {
        holder["seat"] = seat_id(s);
        return;
      }
  };
  if (t.contains("sizes") && t["sizes"].is_object())
    for (const auto& st : kStreets)
      if (t["sizes"].contains(std::string(st)) && t["sizes"][std::string(st)].is_array())
        for (auto& e : t["sizes"][std::string(st)]) map_seat(e);
  if (t.contains("edits") && t["edits"].is_array())
    for (auto& e : t["edits"]) map_seat(e);
  Json j = impl_->j;
  j["tree"] = t;
  return j.dump();
}

SpotSetup::EditCounts SpotSetup::edit_counts() const {
  EditCounts c;
  const Json& t = impl_->tree();
  const auto it = t.find("edits");
  if (it == t.end() || !it->is_array()) return c;
  for (const auto& e : *it) {
    const std::string op = e.is_object() ? e.value("op", std::string()) : std::string();
    if (op == "add_size") ++c.added;
    else if (op == "remove_action") ++c.removed;
    else ++c.other;
  }
  return c;
}

std::string SpotSetup::field_for_pointer(std::string_view p) const {
  auto seat_of = [&](std::string_view id) -> int {
    for (int s = 0; s < 2; ++s)
      if (seat_id(s) == id) return s;
    return -1;
  };
  auto next = [](std::string_view s) {
    const size_t i = s.find('/');
    return std::pair{s.substr(0, i), i == std::string_view::npos ? std::string_view() : s.substr(i + 1)};
  };
  if (p.starts_with("/spot/")) p = p.substr(5);
  if (p == "/start/board" || p == "/start/street") return "board";
  if (p == "/start/pot") return "pot";
  if (p.starts_with("/seats/")) {
    const auto [idx, rest] = next(p.substr(7));
    const int pi = idx == "0" ? 0 : idx == "1" ? 1 : -1;
    if (pi < 0) return "";
    const bool oop = impl_->player[0] == pi;
    if (rest == "range" || rest == "range_weights") return oop ? "range.oop" : "range.ip";
    if (rest == "stack") return oop ? "stack.oop" : "stack.ip";
    if (rest == "committed") return "pot";
    return "";
  }
  if (p == "/game/bb") return "bb";
  if (p == "/game/rake/pct") return "rake.pct";
  if (p == "/game/rake/cap" || p.starts_with("/game/rake/cap_tiers")) return "rake.cap";  // UA5: the tiers' cap
  if (p.starts_with("/tree/sizes/donk/")) {
    const std::string_view st = next(p.substr(17)).first;
    return st == "turn" ? "size.turn.donk" : st == "river" ? "size.river.donk" : "";
  }
  if (p.starts_with("/tree/sizes/")) {
    const auto [street, rest] = next(p.substr(12));
    const int st = street_index(street);
    if (st < 0) return "";
    const auto [idx, member_rest] = next(rest);
    const std::string_view member = next(member_rest).first;
    if (member != "bet" && member != "raise") return "";
    const Json& t = impl_->tree();
    const Json* arr = nullptr;
    if (const auto s = t.find("sizes"); s != t.end() && s->is_object())
      if (const auto a = s->find(std::string(street)); a != s->end() && a->is_array()) arr = &*a;
    size_t i = 0;
    const auto r = std::from_chars(idx.data(), idx.data() + idx.size(), i);
    if (!arr || r.ec != std::errc() || i >= arr->size()) return "";
    int seat = seat_of((*arr)[i].value("seat", std::string()));
    if (const auto ro = (*arr)[i].find("role"); ro != (*arr)[i].end() && ro->is_string())
      seat = *ro == "OOP" ? 0 : *ro == "IP" ? 1 : -1;
    if (seat < 0) return "";
    return "size." + std::string(street) + (seat == 0 ? ".oop." : ".ip.") + std::string(member);
  }
  if (p == "/tree/allin_threshold_pct_stack") return "opt.allin_threshold";
  if (p == "/tree/add_allin" || p.starts_with("/tree/add_allin/")) return "opt.add_allin_max_pot";
  if (p == "/tree/add_allin_spr") return "opt.add_allin_spr";
  if (p == "/tree/force_allin_spr") return "opt.force_allin_spr";
  if (p == "/tree/merging") return "opt.merging_pct";
  if (p.starts_with("/tree/raise_cap")) {  // shown as the betting cap's bets per street (L3)
    const std::string_view i = p.size() > 16 ? p.substr(16) : std::string_view();
    return i == "1" ? "opt.bets.turn" : i == "2" ? "opt.bets.river" : "opt.bets.flop";
  }
  if (p == "/tree/min_bet") return "opt.min_bet";
  if (p == "/tree/one_size_after_raise/bet" || p.starts_with("/tree/one_size_after_raise/bet/"))
    return "opt.one_size.bet";
  if (p == "/tree/one_size_after_raise/raise" || p.starts_with("/tree/one_size_after_raise/raise/"))
    return "opt.one_size.raise";
  return "";
}

std::string plo_exact_solve_block_reason(const std::string& spot_json, uint64_t est_bytes,
                                         uint64_t avail_bytes) {
  const auto setup = SpotSetup::parse(spot_json);
  if (!setup || !setup->is_omaha()) return {};
  if (setup->start_street() == 0 && setup->spr() >= 5.0)
    return "Single-raised-pot flops are too large to solve exactly. Solve a turn root, or study it in the blueprint.";
  if (setup->start_street() <= 1 && est_bytes > 0 && avail_bytes > 0 &&
      double(est_bytes) > 0.8 * double(avail_bytes)) {
    return "Needs about " + NumberFormat::bytes(est_bytes) + "; this machine has " +
           NumberFormat::bytes(avail_bytes) + ".";
  }
  return {};
}

}  // namespace gs::app
