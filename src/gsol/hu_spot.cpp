#include "gsol/hu_spot.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

namespace gs::solfile {

namespace {

[[noreturn]] void unsupported(const std::string& what) {
  throw std::invalid_argument("spot: " + what + " is not supported by the interim spot adapter (E4 adds it)");
}

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

// Pio size list -> engine size list (tree_config.hpp): a bare number is % of the pot; "allin" = "a".
std::string to_engine_sizes(const std::string& text, bool pio) {
  if (!pio) return text;
  std::string out;
  size_t p = 0;
  while (p <= text.size()) {
    size_t q = text.find(',', p);
    if (q == std::string::npos) q = text.size();
    std::string el = trim(std::string_view(text).substr(p, q - p));
    std::string lower = el;
    for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (!el.empty()) {
      if (std::all_of(el.begin(), el.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; }))
        el += "%";
      else if (lower == "allin" || lower == "all-in")
        el = "a";
      out += (out.empty() ? "" : ", ") + el;
    }
    p = q + 1;
  }
  return out;
}

int32_t chips(const json::Value& v, const std::string& what) {
  const double d = v.as_number(what);
  if (d <= 0 || d != std::floor(d) || d > 1e9) unsupported(what + " that is not a positive whole number of chips");
  return int32_t(d);
}

Street street_of(const std::string& s) {
  if (s == "flop") return Street::kFlop;
  if (s == "turn") return Street::kTurn;
  if (s == "river") return Street::kRiver;
  throw std::invalid_argument("spot: start.street must be flop, turn or river for the HU postflop engine");
}

}  // namespace

HuSpot compile_hu_spot(const std::string& text) {
  json::Value v = json::parse(text);
  if (v["schema"].is_string() && v["schema"].as_string() == "gs.spotdoc/1") v = v["spot"];
  return compile_hu_spot(v);
}

HuSpot compile_hu_spot(const json::Value& spot) {
  if (!spot.is_object() || !spot["schema"].is_string() || spot["schema"].as_string() != "gs.spot/1")
    throw std::invalid_argument("spot: not a gs.spot/1 object");
  HuSpot h;
  h.canonical_json = json::canonical(spot);

  const json::Value& game = spot["game"];
  if (const json::Value* r = game.find("rake"); r && r->is_object())
    if (const json::Value* pct = r->find("pct"); pct && pct->is_number() && pct->as_number() != 0) unsupported("rake");
  if (const json::Value* cu = game.find("chip_unit"); cu && cu->is_number() && cu->as_number() != 1)
    unsupported("chip_unit other than 1");

  // Seats: seat 0 = OOP = start.to_act (default: the first in_hand seat, else the first player).
  const auto& players = spot["players"].as_array("players");
  if (players.size() != 2) throw std::invalid_argument("spot: the HU postflop engine needs exactly 2 players");
  const json::Value& start = spot["start"];
  std::string first;
  if (const json::Value* ta = start.find("to_act"); ta && ta->is_string()) first = ta->as_string();
  else if (const json::Value* ih = start.find("in_hand"); ih && ih->is_array() && !ih->as_array().empty())
    first = ih->as_array()[0].as_string("start.in_hand[0]");
  else first = players[0]["id"].as_string("players[0].id");
  int oop = -1;
  for (int i = 0; i < 2; ++i)
    if (players[size_t(i)]["id"].as_string("players[].id") == first) oop = i;
  if (oop < 0) throw std::invalid_argument("spot: start.to_act names no player");
  const std::array<const json::Value*, 2> seat{&players[size_t(oop)], &players[size_t(1 - oop)]};
  const double pot = start["pot"].as_number("start.pot");
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = h.meta.seats[size_t(s)];
    m.id = (*seat[size_t(s)])["id"].as_string("players[].id");
    m.role = s == 0 ? "OOP" : "IP";
    if (const json::Value* r = seat[size_t(s)]->find("role"); r && r->is_string() && r->as_string() != m.role)
      throw std::invalid_argument("spot: player " + m.id + " has role " + r->as_string() + " but acts " +
                                  (s == 0 ? "first" : "second"));
    m.stack = chips((*seat[size_t(s)])["stack"], "players[].stack");
    m.start_committed = pot / 2;
    if (const json::Value* c = start.find("committed"); c && c->is_object())
      if (const json::Value* x = c->find(m.id); x && x->is_number()) m.start_committed = x->as_number();
  }
  if (h.meta.seats[0].stack != h.meta.seats[1].stack) unsupported("unequal stacks");

  // Board and street.
  const auto board = parse_cards(start["board"].as_string("start.board"));
  if (!board || board->size() < 3 || board->size() > 5) throw std::invalid_argument("spot: bad start.board");
  if (popcount(mask_of(*board)) != int(board->size())) throw std::invalid_argument("spot: duplicate board card");
  h.board = *board;
  TreeConfig& c = h.config;
  c.initial_street = street_of(start["street"].as_string("start.street"));
  if (int(h.board.size()) != 3 + street_index(c.initial_street))
    throw std::invalid_argument("spot: start.board does not match start.street");
  c.starting_pot = chips(start["pot"], "start.pot");
  c.effective_stack = int32_t(h.meta.seats[0].stack);

  // Ranges.
  const json::Value& ranges = spot["ranges"];
  for (int s = 0; s < 2; ++s) {
    const json::Value* r = ranges.find(h.meta.seats[size_t(s)].id);
    if (!r) throw std::invalid_argument("spot: no range for " + h.meta.seats[size_t(s)].id);
    h.ranges[size_t(s)] = Range::parse(r->as_string("ranges"));
  }

  // Tree.
  const json::Value& t = spot["tree"];
  if (t["kind"].as_string("tree.kind") != "sizes") unsupported("tree.kind \"" + t["kind"].as_string() + "\"");
  const bool pio = !t.find("syntax") || t["syntax"].is_null() || t["syntax"].as_string("tree.syntax") == "pio";
  auto num_or = [&](const char* k, double d) {
    const json::Value* x = t.find(k);
    return x && x->is_number() ? x->as_number() : d;
  };
  c.add_allin_threshold = num_or("add_allin_spr", 0);
  c.force_allin_threshold = num_or("force_allin_spr", 0);
  c.merging_threshold = num_or("merging", 0);
  for (const char* k : {"allin_threshold_pct_stack", "add_allin", "min_bet", "one_size_after_raise"})
    if (const json::Value* x = t.find(k); x && !x->is_null()) unsupported(std::string("tree.") + k);
  if (const json::Value* x = t.find("dont_3bet"); x && x->is_bool() && x->as_bool()) unsupported("tree.dont_3bet");
  if (const json::Value* x = t.find("force_flop"); x && x->is_string() && x->as_string() != "none")
    unsupported("tree.force_flop");
  if (const json::Value* x = t.find("cap_mode"); x && x->is_string() && x->as_string() != "nl")
    unsupported("tree.cap_mode \"" + x->as_string() + "\"");
  if (const json::Value* x = t.find("edits"); x && x->is_array() && !x->as_array().empty()) unsupported("tree.edits");
  if (const json::Value* rc = t.find("raise_cap"); rc && rc->is_array()) {
    const auto& a = rc->as_array();
    for (size_t i = 0; i < a.size() && i < 3; ++i) c.max_raises[i] = a[i].is_null() ? -1 : int(a[i].as_int("tree.raise_cap"));
  }
  const json::Value& sizes = t["sizes"];
  static constexpr const char* kStreets[3] = {"flop", "turn", "river"};
  for (int st = 0; st < 3; ++st) {
    const json::Value* list = sizes.find(kStreets[st]);
    if (!list || list->is_null()) continue;
    for (const json::Value& e : list->as_array(kStreets[st])) {
      const std::string& sid = e["seat"].as_string("tree.sizes[].seat");
      int p = -1;
      for (int s = 0; s < 2; ++s)
        if (h.meta.seats[size_t(s)].id == sid) p = s;
      if (p < 0) throw std::invalid_argument("spot: tree.sizes names an unknown seat " + sid);
      const std::string bet = e.find("bet") && e["bet"].is_string() ? e["bet"].as_string() : "";
      const std::string raise = e.find("raise") && e["raise"].is_string() ? e["raise"].as_string() : "";
      c.sizes[size_t(st)][size_t(p)] = BetSizeOptions::parse(to_engine_sizes(bet, pio), to_engine_sizes(raise, pio));
    }
  }
  if (const json::Value* donk = sizes.find("donk"); donk && donk->is_object())
    for (int st = 1; st < 3; ++st)
      if (const json::Value* d = donk->find(kStreets[st]); d && d->is_string() && !trim(d->as_string()).empty())
        c.donk_sizes[size_t(st)] = parse_bet_sizes(to_engine_sizes(d->as_string(), pio), false);
  c.validate();
  return h;
}

HuSpotCompiler& hu_spot_compiler() {
  static HuSpotCompiler f = static_cast<HuSpot (*)(const std::string&)>(&compile_hu_spot);
  return f;
}

}  // namespace gs::solfile
