#include "session/hu_spot.hpp"

#include <cctype>
#include <cmath>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "session/json_lite.hpp"

namespace gs::session {

namespace {

using json::Value;

[[noreturn]] void bad(const std::string& where, const std::string& what) {
  throw std::invalid_argument(where + ": " + what);
}

const Value& need(const Value& v, const std::string& key, const std::string& where) {
  const Value* m = v.opt(key);
  if (!m) bad(where + "/" + key, "missing");
  return *m;
}

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

}  // namespace

std::string pio_sizes_to_engine(const std::string& sizes) {
  std::string out;
  size_t pos = 0;
  while (pos <= sizes.size()) {
    const size_t end = std::min(sizes.find(',', pos), sizes.size());
    const std::string tok = trim(sizes.substr(pos, end - pos));
    pos = end + 1;
    if (tok.empty()) continue;
    bool number = true;
    for (const char c : tok) number = number && (std::isdigit(static_cast<unsigned char>(c)) || c == '.');
    if (!out.empty()) out += ',';
    out += number ? tok + "%" : tok;
  }
  return out;
}

HuSpot compile_hu_spot_interim(const std::string& text) {
  const Value doc = json::parse(text);
  const Value* root = &doc;
  if (const Value* s = doc.get("schema"); s && s->is_string() && s->str == "gs.spotdoc/1") root = &need(doc, "spot", "");
  const Value& spot = *root;
  if (!spot.is_object()) bad("", "a gs.spot/1 object is required");
  if (const Value* s = spot.get("schema"); !s || !s->is_string() || s->str != "gs.spot/1")
    bad("/schema", "must be \"gs.spot/1\"");

  HuSpot h;
  h.spot_json = text;

  if (const Value* game = spot.opt("game")) {
    if (const Value* cu = game->opt("chip_unit"); cu && cu->num != 1)
      bad("/game/chip_unit", "only 1 is supported by the interim spot adapter (E4)");
    if (const Value* rake = game->opt("rake"))
      if (const Value* pct = rake->opt("pct"); pct && pct->num != 0) h.warnings.push_back("rake ignored (E15)");
  }

  // Players: seat 0 = OOP.
  const Value& players = need(spot, "players", "");
  if (!players.is_array() || players.arr.size() != 2) bad("/players", "the HU engine needs exactly 2 players");
  std::array<int, 2> order{0, 1};
  {
    const Value* r0 = players.arr[0].opt("role");
    if (r0 && r0->is_string() && r0->str == "IP") order = {1, 0};
  }
  std::array<double, 2> stack{};
  for (int s = 0; s < 2; ++s) {
    const Value& p = players.arr[size_t(order[size_t(s)])];
    const std::string where = "/players/" + std::to_string(order[size_t(s)]);
    const Value& id = need(p, "id", where);
    if (!id.is_string() || id.str.empty()) bad(where + "/id", "must be a non-empty string");
    h.seat_ids[size_t(s)] = id.str;
    if (const Value* role = p.opt("role"); role && role->is_string()) h.roles[size_t(s)] = role->str;
    stack[size_t(s)] = need(p, "stack", where).num;
    if (!(stack[size_t(s)] > 0)) bad(where + "/stack", "must be > 0");
  }
  if (stack[0] != stack[1]) h.warnings.push_back("stacks differ; the HU engine uses the effective stack");

  const Value& start = need(spot, "start", "");
  const Value& board = need(start, "board", "/start");
  const auto cards = board.is_string() ? parse_cards(board.str) : std::nullopt;
  if (!cards || cards->size() < 3 || cards->size() > 5) bad("/start/board", "needs 3, 4 or 5 cards");
  if (popcount(mask_of(*cards)) != int(cards->size())) bad("/start/board", "duplicate card");
  h.board = *cards;
  const Street street = Street(h.board.size() - 3);
  if (const Value* st = start.opt("street"); st && st->is_string() && st->str != street_name(street))
    bad("/start/street", "does not match the board");
  const double pot = need(start, "pot", "/start").num;
  if (!(pot > 0)) bad("/start/pot", "must be > 0");
  if (std::fabs(pot - std::round(pot)) > 1e-9) h.warnings.push_back("pot rounded to whole chips");
  h.config.initial_street = street;
  h.config.starting_pot = int32_t(std::llround(pot));
  h.config.effective_stack = int32_t(std::llround(std::min(stack[0], stack[1])));
  h.start_committed = {0.5 * pot, 0.5 * pot};
  if (const Value* c = start.opt("committed"); c && c->is_object())
    for (int s = 0; s < 2; ++s)
      if (const Value* v = c->opt(h.seat_ids[size_t(s)]); v && v->is_number()) h.start_committed[size_t(s)] = v->num;

  const Value& ranges = need(spot, "ranges", "");
  for (int s = 0; s < 2; ++s) {
    const Value* r = ranges.opt(h.seat_ids[size_t(s)]);
    if (!r || !r->is_string()) bad("/ranges/" + h.seat_ids[size_t(s)], "missing");
    h.range_text[size_t(s)] = r->str;
  }

  const Value& tree = need(spot, "tree", "");
  if (const Value* k = tree.opt("kind"); !k || !k->is_string() || k->str != "sizes")
    bad("/tree/kind", "the HU engine implements only \"sizes\"");
  bool pio = true;
  if (const Value* syn = tree.opt("syntax"); syn && syn->is_string()) {
    if (syn->str == "engine") pio = false;
    else if (syn->str != "pio") bad("/tree/syntax", "must be \"pio\" or \"engine\"");
  }
  auto conv = [&](const std::string& s) { return pio ? pio_sizes_to_engine(s) : s; };
  TreeConfig& cfg = h.config;
  cfg.add_allin_threshold = 0;
  cfg.force_allin_threshold = 0;
  cfg.merging_threshold = 0;
  if (const Value* v = tree.opt("add_allin_spr")) cfg.add_allin_threshold = v->num;
  if (const Value* v = tree.opt("force_allin_spr")) cfg.force_allin_threshold = v->num;
  if (const Value* v = tree.opt("merging")) cfg.merging_threshold = v->num;
  if (const Value* sizes = tree.opt("sizes")) {
    static const char* kStreets[] = {"flop", "turn", "river"};
    for (int s = street_index(street); s < kNumStreets; ++s) {
      const Value* list = sizes->opt(kStreets[s]);
      if (!list) continue;
      for (size_t k = 0; k < list->arr.size(); ++k) {
        const Value& e = list->arr[k];
        const std::string where = std::string("/tree/sizes/") + kStreets[s] + "/" + std::to_string(k);
        const Value& seat = need(e, "seat", where);
        int p = -1;
        for (int q = 0; q < 2; ++q)
          if (seat.is_string() && seat.str == h.seat_ids[size_t(q)]) p = q;
        if (p < 0) bad(where + "/seat", "unknown seat");
        const Value* b = e.opt("bet");
        const Value* r = e.opt("raise");
        try {
          cfg.sizes[size_t(s)][size_t(p)] =
              BetSizeOptions::parse(conv(b && b->is_string() ? b->str : ""), conv(r && r->is_string() ? r->str : ""));
        } catch (const std::invalid_argument& ex) {
          bad(where, ex.what());
        }
      }
    }
    if (const Value* donk = sizes->opt("donk"))
      for (int s = 1; s < kNumStreets; ++s)
        if (const Value* d = donk->opt(kStreets[s]); d && d->is_string() && !trim(d->str).empty()) {
          try {
            cfg.donk_sizes[size_t(s)] = parse_bet_sizes(conv(d->str), false);
          } catch (const std::invalid_argument& ex) {
            bad(std::string("/tree/sizes/donk/") + kStreets[s], ex.what());
          }
        }
  }
  if (const Value* cap = tree.opt("raise_cap"); cap && cap->is_array()) {
    for (size_t s = 0; s < 3 && s < cap->arr.size(); ++s)
      if (cap->arr[s].is_number()) cfg.max_raises[s] = int(cap->arr[s].num);
    const Value* mode = tree.opt("cap_mode");
    if (!mode || !mode->is_string() || mode->str != "limit")
      h.warnings.push_back("raise_cap applied with cap_mode \"limit\" (\"nl\" arrives with E4b)");
  }
  for (const char* k : {"allin_threshold_pct_stack", "add_allin", "min_bet", "one_size_after_raise"})
    if (tree.opt(k)) h.warnings.push_back(std::string("tree option ") + k + " ignored (E4 / E4b)");
  if (const Value* v = tree.opt("dont_3bet"); v && v->is_bool() && v->b) h.warnings.push_back("dont_3bet ignored (E4b)");
  if (const Value* v = tree.opt("force_flop"); v && v->is_string() && v->str != "none")
    h.warnings.push_back("force_flop ignored (E4b)");
  if (const Value* v = tree.opt("edits"); v && !v->arr.empty()) bad("/tree/edits", "tree edits arrive in v0.2 (E8)");
  try {
    cfg.validate();
  } catch (const std::invalid_argument& ex) {
    bad("/tree", ex.what());
  }
  return h;
}

HuEngineOptions parse_hu_engine_options(const std::string& text) {
  HuEngineOptions o;
  if (trim(text).empty()) return o;
  const Value v = json::parse(text);
  if (!v.is_object()) throw std::invalid_argument("engine options: a JSON object is required");
  if (const Value* b = v.opt("backend")) {
    if (!b->is_string() || (b->str != "hybrid" && b->str != "cpu"))
      throw std::invalid_argument("engine options: backend must be \"hybrid\" or \"cpu\"");
    o.backend = b->str;
  }
  if (const Value* i = v.opt("isomorphism"); i && i->is_bool()) o.isomorphism = i->b;
  if (const Value* f = v.opt("gpu_fraction"); f && f->is_number()) o.gpu_fraction = f->num;
  if (const Value* t = v.opt("_test_fail_hybrid"); t && t->is_bool()) o.test_fail_hybrid = t->b;
  return o;
}

}  // namespace gs::session
