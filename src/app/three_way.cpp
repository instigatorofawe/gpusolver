#include "app/three_way.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;
using ojson = nlohmann::ordered_json;  // the patches keep the key order

namespace {

constexpr std::array<const char*, 3> kStreets = {"flop", "turn", "river"};

// The spot of a gs.spot/2 text or of a gs.spotdoc/2 holding one; null when the text is neither.
json spot_of(std::string_view text) {
  json j = json::parse(text, nullptr, false);
  if (!j.is_object()) return nullptr;
  if (const auto it = j.find("spot"); it != j.end() && it->is_object() && !j.contains("seats")) return *it;
  return j;
}

// Type-checked member reads: null counts as absent; another type is "wrong" (the caller decides).
const json* member(const json& o, const char* key) {
  if (!o.is_object()) return nullptr;
  const auto it = o.find(key);
  return it == o.end() || it->is_null() ? nullptr : &*it;
}
std::optional<std::string> str_of(const json& o, const char* key) {
  const json* m = member(o, key);
  return m && m->is_string() ? std::optional<std::string>(m->get<std::string>()) : std::nullopt;
}
std::optional<double> num_of(const json& o, const char* key) {
  const json* m = member(o, key);
  return m && m->is_number() ? std::optional<double>(m->get<double>()) : std::nullopt;
}

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return s.substr(i);
}

std::optional<double> number(const std::string& t) {
  if (t.empty()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (!end || *end || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::string num_text(double v) {
  std::string s = NumberFormat::fixed(v, 2);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = s.back() == '.';
    s.pop_back();
    if (dot) break;
  }
  return s;
}

const char* street_of_board(size_t cards) { return cards == 3 ? "flop" : cards == 4 ? "turn" : "river"; }

// The menu keys the tab keeps right: the sizes, the syntax, the cap (cap_mode "nl" only), and keys that only adjust
// the sizes (all-in thresholds, merging), kept as they are.
bool known_tree_key(const std::string& k) {
  static const char* kKnown[] = {"kind",    "syntax",  "sizes",   "raise_cap", "cap_mode",
                                 "add_allin_spr", "force_allin_spr", "min_bet", "merging",
                                 "allin_threshold_pct_stack", "add_allin"};
  return std::any_of(std::begin(kKnown), std::end(kKnown), [&](const char* x) { return k == x; });
}

struct FieldSpec {
  const char* id;
  const char* label;
  const char* placeholder;
  const char* tip;
};
constexpr FieldSpec kFields[] = {
    {"tw.board", "Board", "QsJh2h", "Three to five cards: the flop, turn or river the spot starts on"},
    {"tw.pot", "Pot", "9", "The pot at the start of the spot, in big blinds"},
    {"tw.stack.0", "Stack", "90", "Chips behind at the start, in big blinds"},
    {"tw.stack.1", "Stack", "90", "Chips behind at the start, in big blinds"},
    {"tw.stack.2", "Stack", "90", "Chips behind at the start, in big blinds"},
    {"tw.range.0", "Range", "22+,A2s+", "The seat's range (weights with :0.5)"},
    {"tw.range.1", "Range", "22+,A2s+", "The seat's range (weights with :0.5)"},
    {"tw.range.2", "Range", "22+,A2s+", "The seat's range (weights with :0.5)"},
    {"tw.flop.bet", "Flop bets", "50", "Flop bet sizes in % of the pot, every player (e.g. 33,75)"},
    {"tw.flop.raise", "Flop raises", "a", "Flop raise sizes, every player (3x, or a for all-in)"},
    {"tw.turn.bet", "Turn bets", "50", "Turn bet sizes in % of the pot, every player"},
    {"tw.turn.raise", "Turn raises", "a", "Turn raise sizes, every player"},
    {"tw.river.bet", "River bets", "50", "River bet sizes in % of the pot, every player"},
    {"tw.river.raise", "River raises", "a", "River raise sizes, every player"},
    {"tw.raise_cap", "Betting cap", "none",
     "Bets a street, the opening bet included; the last one allowed is all-in only. One number for every street, "
     "or flop / turn / river; empty: no cap"},
    {"tw.max_seconds", "Stop after", "none", "Stop the solve after this many seconds (empty: no time limit)"},
    {"tw.max_iter", "Max iterations", "none",
     "Stop after this many iterations (rounds of sampled traversals per seat; empty: no limit)"},
    {"tw.target", "Stop at", "none",
     "Stop when the sampled exploitability (the mean best-response gain of the three seats, % of the starting pot) "
     "reaches this value; it is an upward-biased estimate. Empty: stop by time or iterations"},
    {"tw.threads", "Threads", "auto", "Solver threads (empty: the profile's default)"},
};
static_assert(std::size(kFields) == ThreeWayTabModel::kFieldCount);

}  // namespace

// ---- The spot ----------------------------------------------------------------------------------------------------

bool is_three_way_spot(std::string_view text) {
  if (is_preflop_spot(text)) return false;
  return spot_seat_count(text) == 3;
}

ThreeWaySpot read_three_way_spot(std::string_view text) {
  ThreeWaySpot s;
  if (!is_three_way_spot(text)) return s;
  const json j = spot_of(text);
  const json* seats = member(j, "seats");
  const json* start = member(j, "start");
  if (!seats || !seats->is_array() || seats->size() != 3 || !start || !start->is_object()) return s;
  if (const json* g = member(j, "game"))
    if (const auto bb = num_of(*g, "bb"); bb && *bb > 0) s.bb = *bb;
  s.board = str_of(*start, "board").value_or("");
  s.pot = num_of(*start, "pot").value_or(0);
  for (size_t i = 0; i < 3; ++i) {
    const json& seat = (*seats)[i];
    s.ids[i] = str_of(seat, "id").value_or("Seat " + std::to_string(i + 1));
    s.stacks[i] = num_of(seat, "stack").value_or(0);
    s.ranges[i] = str_of(seat, "range").value_or("");
  }
  s.readable = true;
  // The bet menu.
  const json* tree = member(j, "tree");
  auto shown_only = [&](std::string note) {
    s.menu_editable = false;
    if (s.menu_note.empty()) s.menu_note = std::move(note);
  };
  s.menu_editable = true;
  if (!tree || !tree->is_object()) {
    shown_only("No bet menu in the spot: the engine's defaults apply.");
    return s;
  }
  if (str_of(*tree, "kind").value_or("sizes") != "sizes") shown_only("The tree is not a sizes tree: kept as it is.");
  if (const json* syn = member(*tree, "syntax")) {
    if (!syn->is_string()) shown_only("Unreadable tree syntax: kept as it is.");
    else s.pio_syntax = syn->get<std::string>() != "engine";
  }
  for (const auto& [k, v] : tree->items())
    if (!v.is_null() && !known_tree_key(k)) shown_only("The tree has \"" + k + "\": the menu is shown, kept as the file has it.");
  if (const json* cm = member(*tree, "cap_mode"); cm && !(cm->is_string() && cm->get<std::string>() == "nl"))
    shown_only("Another cap mode: the menu is shown, kept as the file has it.");
  if (const json* rc = member(*tree, "raise_cap")) {
    if (rc->is_number_integer()) {
      s.raise_cap.fill(rc->get<int>());
    } else if (rc->is_array() && rc->size() == 3) {
      for (size_t i = 0; i < 3; ++i) {
        const json& x = (*rc)[i];
        if (x.is_null()) s.raise_cap[i] = -1;
        else if (x.is_number_integer()) s.raise_cap[i] = x.get<int>();
        else shown_only("Unreadable raise cap: kept as the file has it.");
      }
    } else {
      shown_only("Unreadable raise cap: kept as the file has it.");
    }
  }
  const json* sizes = member(*tree, "sizes");
  if (!sizes || !sizes->is_object()) {
    shown_only("No sizes in the tree: kept as it is.");
    return s;
  }
  for (const auto& [k, v] : sizes->items())
    if (!v.is_null() && k != "flop" && k != "turn" && k != "river")
      shown_only("The sizes have \"" + k + "\" (e.g. donk bets): shown, kept as the file has them.");
  for (size_t st = 0; st < 3; ++st) {
    const json* list = member(*sizes, kStreets[st]);
    if (!list) continue;
    if (!list->is_array()) {
      shown_only("Unreadable sizes: kept as the file has them.");
      continue;
    }
    bool first = true;
    for (const json& e : *list) {
      if (!e.is_object()) {
        shown_only("Unreadable sizes: kept as the file has them.");
        continue;
      }
      for (const auto& [k, v] : e.items())
        if (k != "role" && k != "seat" && k != "bet" && k != "raise" && !v.is_null())
          shown_only("A size entry has \"" + k + "\": the menu is shown, kept as the file has it.");
      const json* b = member(e, "bet");
      const json* r = member(e, "raise");
      if ((b && !b->is_string()) || (r && !r->is_string())) {
        shown_only("Sizes that are not text: kept as the file has them.");
        continue;
      }
      const std::string bt = b ? b->get<std::string>() : "", rt = r ? r->get<std::string>() : "";
      if (first) {
        s.bet[st] = bt;
        s.raise[st] = rt;
        first = false;
      } else if (bt != s.bet[st] || rt != s.raise[st]) {
        shown_only("Sizes differ by player: the first entry's shown, all kept.");
      }
    }
  }
  return s;
}

namespace {
// Applies `edit` to the spot (inside a gs.spotdoc/2 too), keeping every other key and the key order.
template <class F>
std::optional<std::string> patch(std::string_view text, F&& edit) {
  if (!read_three_way_spot(text).readable) return std::nullopt;
  ojson j = ojson::parse(text, nullptr, false);
  if (!j.is_object()) return std::nullopt;
  ojson* sp = &j;
  if (const auto it = j.find("spot"); it != j.end() && it->is_object() && !j.contains("seats")) sp = &*it;
  if (!edit(*sp)) return std::nullopt;
  return j.dump();
}
}  // namespace

std::optional<std::string> patch_three_way_board(std::string_view text, const std::string& board) {
  const auto cards = parse_board_text(board);
  if (!cards || cards->size() < 3) return std::nullopt;
  return patch(text, [&](ojson& s) {
    s["start"]["board"] = format_board(*cards);
    s["start"]["street"] = street_of_board(cards->size());
    return true;
  });
}

std::optional<std::string> patch_three_way_pot(std::string_view text, double chips) {
  return patch(text, [&](ojson& s) {
    s["start"]["pot"] = std::llround(chips);
    return true;
  });
}

std::optional<std::string> patch_three_way_stack(std::string_view text, int seat, double chips) {
  if (seat < 0 || seat > 2) return std::nullopt;
  return patch(text, [&](ojson& s) {
    s["seats"][size_t(seat)]["stack"] = std::llround(chips);
    return true;
  });
}

std::optional<std::string> patch_three_way_range(std::string_view text, int seat, const std::string& range) {
  if (seat < 0 || seat > 2) return std::nullopt;
  return patch(text, [&](ojson& s) {
    s["seats"][size_t(seat)]["range"] = range;
    return true;
  });
}

std::optional<std::string> patch_three_way_menu(std::string_view text, const std::array<std::string, 3>& bet,
                                                const std::array<std::string, 3>& raise,
                                                const std::array<int, 3>& raise_cap) {
  const ThreeWaySpot cur = read_three_way_spot(text);
  if (!cur.readable || !cur.menu_editable) return std::nullopt;
  return patch(text, [&](ojson& s) {
    ojson& tree = s["tree"];
    ojson& sizes = tree["sizes"];
    for (size_t st = 0; st < 3; ++st) {
      // The roles the file lists keep their entries (MID without one plays IP's sizes); a new street gets OOP and IP.
      std::vector<ojson> keys;
      if (const auto it = sizes.find(kStreets[st]); it != sizes.end() && it->is_array())
        for (const ojson& e : *it) {
          ojson k = ojson::object();
          if (e.contains("role")) k["role"] = e["role"];
          if (e.contains("seat")) k["seat"] = e["seat"];
          keys.push_back(k);
        }
      if (keys.empty()) keys = {ojson{{"role", "OOP"}}, ojson{{"role", "IP"}}};
      ojson list = ojson::array();
      for (ojson k : keys) {
        if (!bet[st].empty()) k["bet"] = bet[st];
        if (!raise[st].empty()) k["raise"] = raise[st];
        list.push_back(k);
      }
      sizes[kStreets[st]] = list;
    }
    const bool none = std::all_of(raise_cap.begin(), raise_cap.end(), [](int x) { return x < 0; });
    if (none) {
      tree.erase("raise_cap");
    } else {
      ojson rc = ojson::array();
      for (int x : raise_cap) rc.push_back(x < 0 ? ojson(nullptr) : ojson(x));
      tree["raise_cap"] = rc;
    }
    return true;
  });
}

std::string three_way_seat_label(const ThreeWaySpot& s, int seat) {
  if (seat < 0 || seat > 2) return "Seat " + std::to_string(seat + 1);
  const std::string role(kThreeWayRoles[size_t(seat)]);
  return s.ids[size_t(seat)].empty() ? role : role + " (" + s.ids[size_t(seat)] + ")";
}

SpotDocument three_way_document() {
  json t = {{"kind", "sizes"}, {"syntax", "pio"}};
  for (const char* st : kStreets)
    t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50"}, {"raise", "a"}}};
  const json spot = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "nlhe"}, {"bb", 100}, {"sb", 50}, {"chip_unit", 1}}},
      {"seats",
       {{{"id", "SB"}, {"stack", 9000}, {"range", "22+,A2s+,K9s+,QTs+,JTs,ATo+,KJo+"}},
        {{"id", "BB"}, {"stack", 9000}, {"range", "22+,A2s+,K5s+,Q8s+,J8s+,T8s+,98s,A8o+,KTo+,QTo+,JTo"}},
        {{"id", "BTN"},
         {"stack", 9000},
         {"range", "22+,A2s+,K2s+,Q5s+,J7s+,T7s+,97s+,87s,A2o+,K9o+,Q9o+,J9o+,T9o"}}}},
      {"start", {{"street", "flop"}, {"board", "QsJh2h"}, {"pot", 900}}},
      {"tree", t}};
  SpotDocument d;
  d.name = "3-way SB, BB, BTN QsJh2h";
  d.spot_json = spot.dump();
  SpotDocument::Engine e;
  e.engine_id = "nlhe_mccfr";
  const auto presets = gs::api::abstraction_presets();
  size_t def = 0;
  for (size_t i = 0; i < presets.size(); ++i)
    if (presets[i].id == "default") def = i;
  e.options_json = with_abstraction_preset("{}", def);
  d.engine = e;
  gs::api::Targets tg;
  tg.target_metric = 0;
  tg.max_seconds = 120;
  d.targets = tg;
  return d;
}

// ---- The tab model -----------------------------------------------------------------------------------------------

ThreeWayTabModel::ThreeWayTabModel(Workspace& ws) : ws_(ws) {
  fields_.resize(kFieldCount);
  drafts_.resize(kFieldCount);
  for (int i = 0; i < kFieldCount; ++i) {
    fields_[size_t(i)].id = kFields[i].id;
    fields_[size_t(i)].label = kFields[i].label;
    fields_[size_t(i)].placeholder = kFields[i].placeholder;
    fields_[size_t(i)].tip = kFields[i].tip;
  }
  sync();
}

std::string ThreeWayTabModel::field_text_from_doc(int i) const {
  const SpotDocument& d = ws_.document().doc();
  const gs::api::Targets t = ws_.go_targets();
  const ThreeWaySpot& s = spot_;
  switch (i) {
    case kBoard: return s.board;
    case kPot: return s.readable ? num_text(s.pot / s.bb) : std::string();
    case kStack0:
    case kStack1:
    case kStack2: return s.readable ? num_text(s.stacks[size_t(i - kStack0)] / s.bb) : std::string();
    case kRange0:
    case kRange1:
    case kRange2: return s.ranges[size_t(i - kRange0)];
    case kFlopBet:
    case kTurnBet:
    case kRiverBet: return s.bet[size_t((i - kFlopBet) / 2)];
    case kFlopRaise:
    case kTurnRaise:
    case kRiverRaise: return s.raise[size_t((i - kFlopRaise) / 2)];
    case kBettingCap: return s.readable ? betting_cap_text(s.raise_cap) : std::string();
    case kMaxSeconds: return t.max_seconds > 0 ? num_text(t.max_seconds) : std::string();
    case kMaxIterations: return t.max_iterations > 0 ? std::to_string(t.max_iterations) : std::string();
    case kTarget: return t.target_metric > 0 ? num_text(t.target_metric) : std::string();
    case kThreads: return d.engine && d.engine->threads > 0 ? std::to_string(d.engine->threads) : std::string();
    default: return {};
  }
}

void ThreeWayTabModel::sync() {
  const SpotDocument& d = ws_.document().doc();
  spot_ = read_three_way_spot(d.spot_json);
  for (int i = 0; i < kFieldCount; ++i) {
    Field& f = fields_[size_t(i)];
    if (i >= kStack0 && i <= kStack2) f.label = seat_label(i - kStack0) + " stack";
    if (i >= kRange0 && i <= kRange2) f.label = seat_label(i - kRange0) + " range";
    f.enabled = !ws_.browse_mode() && (!spot_field(i) || (spot_.readable && (!menu_field(i) || spot_.menu_editable)));
    if (!f.enabled) drafts_[size_t(i)].reset();
    if (drafts_[size_t(i)]) continue;  // the user's text stays until committed or replaced
    const std::string t = field_text_from_doc(i);
    if (t != f.text) {
      f.text = t;
      ++f.rev;
    }
    f.error = false;
    f.message.clear();
  }
  diag_.clear();
  if (!spot_.readable) {
    diag_ = "Error: not a 3-way postflop spot (three seats, starting on the flop, turn or river).";
  } else {
    const gs::api::SpotCheck chk = gs::api::check_spot(d.spot_json);
    for (const auto& dg : chk.diagnostics)
      if (dg.severity >= 1) {
        diag_ = std::string(dg.severity >= 2 ? "Error" : "Warning") + " at " + dg.pointer + ": " + dg.message;
        if (dg.severity >= 2) break;
      }
    if (!chk.status.ok() && !diag_.starts_with("Error")) diag_ = "Error: " + chk.status.message;
  }
  ++revision_;
}

std::string ThreeWayTabModel::validate(int i, const std::string& raw) const {
  const std::string t = trim(raw);
  if (i == kBoard) {
    std::string err;
    const auto cards = parse_board_text(t, &err);
    if (!cards) return err.empty() ? "three to five cards, e.g. QsJh2h" : err;
    if (cards->size() < 3) return "three to five cards, e.g. QsJh2h";
    return {};
  }
  if (i == kPot || (i >= kStack0 && i <= kStack2)) {
    const auto v = number(t);
    if (!v) return "an amount in big blinds, e.g. 9";
    if (i == kPot ? !(*v > 0) : *v < 0) return i == kPot ? "more than 0" : "at least 0";
    if (*v > 100000) return "at most 100,000 bb";
    const double chips = *v * spot_.bb;  // integer chips (spot_v2.md §4) at the spot's scale
    if (std::abs(chips - std::round(chips)) > 1e-6)
      return "a whole number of chips (" + num_text(spot_.bb) + " chips per bb)";
    return {};
  }
  if (i >= kRange0 && i <= kRange2) {
    if (t.empty()) return "a range is required";
    const gs::api::RangeParse r = gs::api::parse_range(t);
    if (!r.status.ok()) return r.status.message;
    if (!(r.combos > 0)) return "an empty range";
    return {};
  }
  if (i == kBettingCap) {
    std::string err;
    return parse_betting_cap(t, &err) ? std::string() : err;
  }
  if (menu_field(i)) {
    const bool raise = (i - kFlopBet) % 2 == 1;
    if (t.empty()) return raise ? std::string() : "at least one bet size (e.g. 50)";
    const gs::api::SizeParse r = gs::api::parse_sizes(t, raise, spot_.pio_syntax);
    return r.status.ok() ? std::string() : r.status.message;
  }
  if (t.empty()) return {};  // the calculation fields: empty = none / auto
  const auto v = number(t);
  if (!v || *v < 0) return "a number of at least 0";
  if ((i == kMaxIterations || i == kThreads) && std::abs(*v - std::round(*v)) > 1e-9) return "a whole number";
  if (i == kMaxIterations && *v > 4294967295.0) return "at most 4,294,967,295";
  if (i == kThreads && *v > 1024) return "at most 1,024";
  return {};
}

void ThreeWayTabModel::set_field_text(int i, const std::string& text) {
  Field& f = fields_[size_t(i)];
  f.text = text;
  const std::string msg = validate(i, text);
  f.error = !msg.empty();
  f.message = msg;
}

void ThreeWayTabModel::edit_field(int i, const std::string& text) {
  if (i < 0 || i >= kFieldCount || !fields_[size_t(i)].enabled) return;
  drafts_[size_t(i)] = text;
  set_field_text(i, text);
  ++revision_;
}

void ThreeWayTabModel::commit_field(int i) {
  if (i < 0 || i >= kFieldCount || !drafts_[size_t(i)]) return;
  const std::string text = trim(*drafts_[size_t(i)]);
  if (!validate(i, text).empty()) {
    ++revision_;
    return;  // stays a draft with its message; Build is blocked
  }
  drafts_[size_t(i)].reset();
  if (spot_field(i))
    commit_spot(i, text);
  else
    commit_targets(i, text);
  sync();
  ++fields_[size_t(i)].rev;  // the view shows what was committed (the document's form)
}

bool ThreeWayTabModel::commit_spot(int i, const std::string& text) {
  const std::string& cur = ws_.document().doc().spot_json;
  std::optional<std::string> next;
  std::string label = fields_[size_t(i)].label;
  if (i == kBoard) {
    next = patch_three_way_board(cur, text);
  } else if (i == kPot) {
    next = patch_three_way_pot(cur, *number(text) * spot_.bb);
  } else if (i >= kStack0 && i <= kStack2) {
    next = patch_three_way_stack(cur, i - kStack0, *number(text) * spot_.bb);
  } else if (i >= kRange0 && i <= kRange2) {
    next = patch_three_way_range(cur, i - kRange0, text);
  } else if (menu_field(i)) {
    std::array<std::string, 3> bet = spot_.bet, raise = spot_.raise;
    std::array<int, 3> cap = spot_.raise_cap;
    if (i == kBettingCap) {
      const auto c = parse_betting_cap(text);
      if (!c) return false;
      cap = *c;
    } else if ((i - kFlopBet) % 2 == 0) {
      bet[size_t((i - kFlopBet) / 2)] = text;
    } else {
      raise[size_t((i - kFlopRaise) / 2)] = text;
    }
    if (bet == spot_.bet && raise == spot_.raise && cap == spot_.raise_cap) return false;
    next = patch_three_way_menu(cur, bet, raise, cap);
  }
  if (!next || *next == cur) return false;
  return ws_.document().update("Edit " + label, [&](SpotDocument& d) { d.spot_json = *next; });
}

bool ThreeWayTabModel::commit_targets(int i, const std::string& text) {
  const std::optional<double> v = text.empty() ? std::optional<double>(0.0) : number(text);
  if (!v) return false;
  const gs::api::Targets cur = ws_.go_targets();
  return ws_.document().update(std::string("Edit ") + kFields[i].label, [&](SpotDocument& d) {
    if (i == kThreads) {
      SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{ws_.engine_id()});
      e.threads = int32_t(*v);
      d.engine = e;
      return;
    }
    gs::api::Targets t = d.targets.value_or(cur);
    if (i == kMaxSeconds) t.max_seconds = *v;
    if (i == kMaxIterations) t.max_iterations = uint32_t(*v);
    if (i == kTarget) t.target_metric = *v;
    d.targets = t;
  });
}

// ---- Choices -----------------------------------------------------------------------------------------------------

bool ThreeWayTabModel::is_exact_engine() const { return ws_.engine_id() == "mw3_postflop"; }

std::vector<std::string> ThreeWayTabModel::choice_items(std::string_view id) const {
  if (id == "tw.engine") return {"Abstracted (nlhe_mccfr)", "Exact (mw3_postflop)"};
  if (id == "tw.storage") return {"Standard (f32)", "Compressed (c16, ~2x less RAM)"};
  if (id == "tw.isomorphism") return {"On (recommended)", "Off"};
  if (id == "tw.mode") return {"Engine default", "Hogwild (fast)", "Deterministic (bitwise)"};
  if (id == "tw.perf") return {"Balanced", "Background", "Max"};
  if (id == "tw.abstraction") {
    std::vector<std::string> v;
    for (const auto& p : gs::api::abstraction_presets()) v.push_back(abstraction_preset_title(p));
    const SpotDocument& d = ws_.document().doc();
    const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
    if (b.preset < 0 && !b.fingerprint.empty()) {
      const bool synthetic = b.fingerprint.starts_with("synthetic:");
      v.push_back((synthetic ? "Synthetic (testing): " : "From the document: ") +
                  (b.buckets[0] ? NumberFormat::thousands(int64_t(b.buckets[0])) + " buckets a street"
                                : std::string("bucket counts not given")));
    } else if (b.fingerprint.empty()) {
      v.push_back("None: choose one");
    }
    return v;
  }
  return {};
}

int ThreeWayTabModel::choice(std::string_view id) const {
  const SpotDocument& d = ws_.document().doc();
  if (id == "tw.engine") return is_exact_engine() ? 1 : 0;
  if (id == "tw.storage") {
    const json o = json::parse(d.engine ? d.engine->options_json : std::string("{}"), nullptr, false);
    return o.is_object() && o.value("compressed_16bit", false) ? 1 : 0;
  }
  if (id == "tw.isomorphism") {
    const json o = json::parse(d.engine ? d.engine->options_json : std::string("{}"), nullptr, false);
    return o.is_object() && !o.value("isomorphism", true) ? 1 : 0;
  }
  if (id == "tw.mode") {
    const json o = json::parse(d.engine ? d.engine->options_json : std::string("{}"), nullptr, false);
    const std::string m = o.is_object() ? str_of(o, "mode").value_or("") : std::string();
    return m == "hogwild" ? 1 : m == "deterministic" ? 2 : 0;
  }
  if (id == "tw.perf") return ws_.is_on("solver.perf.background") ? 1 : ws_.is_on("solver.perf.max") ? 2 : 0;
  if (id == "tw.abstraction") {
    const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
    return b.preset >= 0 ? b.preset : int(gs::api::abstraction_presets().size());
  }
  return 0;
}

bool ThreeWayTabModel::choice_enabled(std::string_view) const { return !ws_.browse_mode(); }

void ThreeWayTabModel::set_choice(std::string_view id, int index) {
  if (ws_.browse_mode() || index < 0 || index == choice(id)) return;
  auto engine = [this](SpotDocument& d) {
    SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{ws_.engine_id()});
    if (!d.engine) e.options_json = "{}";
    return e;
  };
  if (id == "tw.engine") {
    if (index > 1) return;
    const bool exact = index == 1;
    ws_.document().update("Change Engine", [&](SpotDocument& d) {
      SpotDocument::Engine e = engine(d);
      if (exact) {
        e.engine_id = "mw3_postflop";
        e.options_json = json{{"isomorphism", true}, {"compressed_16bit", false}}.dump();
        if (!d.targets || (d.targets->target_metric == 0 && d.targets->max_iterations == 0 && d.targets->max_seconds == 120)) {
          gs::api::Targets tg;
          tg.target_metric = 0.5;
          tg.max_iterations = 200;
          tg.max_seconds = 0;
          d.targets = tg;
        }
      } else {
        e.engine_id = "nlhe_mccfr";
        const auto presets = gs::api::abstraction_presets();
        size_t def = 0;
        for (size_t i = 0; i < presets.size(); ++i)
          if (presets[i].id == "default") def = i;
        e.options_json = with_abstraction_preset("{}", def);
        if (!d.targets || (d.targets->max_seconds == 0 && d.targets->target_metric == 0.5 && d.targets->max_iterations == 200)) {
          gs::api::Targets tg;
          tg.target_metric = 0;
          tg.max_iterations = 0;
          tg.max_seconds = 120;
          d.targets = tg;
        }
      }
      d.engine = e;
    });
  } else if (id == "tw.storage") {
    if (index > 1 || !is_exact_engine()) return;
    ws_.document().update("Change Storage Precision", [&](SpotDocument& d) {
      SpotDocument::Engine e = engine(d);
      json o = json::parse(e.options_json, nullptr, false);
      if (!o.is_object()) o = json::object();
      o["compressed_16bit"] = (index == 1);
      e.options_json = o.dump();
      d.engine = e;
    });
  } else if (id == "tw.isomorphism") {
    if (index > 1 || !is_exact_engine()) return;
    ws_.document().update("Change Suit Isomorphism", [&](SpotDocument& d) {
      SpotDocument::Engine e = engine(d);
      json o = json::parse(e.options_json, nullptr, false);
      if (!o.is_object()) o = json::object();
      o["isomorphism"] = (index == 0);
      e.options_json = o.dump();
      d.engine = e;
    });
  } else if (id == "tw.mode") {
    if (index > 2) return;
    ws_.document().update("Change Engine Mode", [&](SpotDocument& d) {
      SpotDocument::Engine e = engine(d);
      json o = json::parse(e.options_json, nullptr, false);
      if (!o.is_object()) o = json::object();
      if (index == 0)
        o.erase("mode");
      else
        o["mode"] = index == 1 ? "hogwild" : "deterministic";
      e.options_json = o.dump();
      d.engine = e;
    });
  } else if (id == "tw.perf") {
    static const char* kPerf[] = {"solver.perf.balanced", "solver.perf.background", "solver.perf.max"};
    if (index < 3) ws_.perform(kPerf[index]);
  } else if (id == "tw.abstraction") {
    const auto presets = gs::api::abstraction_presets();
    if (size_t(index) >= presets.size() || presets[size_t(index)].fingerprint.empty()) return;  // the extra item
    ws_.document().update("Change Card Abstraction", [&](SpotDocument& d) {
      SpotDocument::Engine e = engine(d);
      e.options_json = with_abstraction_preset(e.options_json, size_t(index));
      d.engine = e;
    });
  }
  sync();
}

// ---- What the setup means ---------------------------------------------------------------------------------------

std::string ThreeWayTabModel::spot_line() const {
  if (!spot_.readable) return "Not a 3-way postflop spot";
  std::string s;
  for (size_t i = 0; i < 3; ++i) s += spot_.ids[i] + " " + num_text(spot_.stacks[i] / spot_.bb) + "bb · ";
  const auto cards = parse_board_text(spot_.board);
  s += "pot " + num_text(spot_.pot / spot_.bb) + "bb · " + spot_.board;
  if (cards) s += std::string(" (") + street_of_board(cards->size()) + ")";
  return s;
}

std::string ThreeWayTabModel::menu_note() const {
  if (!spot_.readable) return {};
  if (!spot_.menu_editable) return spot_.menu_note;
  return spot_.pio_syntax ? "One menu for every player. Bets in % of the pot, raises as 3x, a for all-in."
                          : "One menu for every player. Sizes in the engine's syntax.";
}

ThreeWayTabModel::AbstractionState ThreeWayTabModel::abstraction_state() const {
  AbstractionState a;
  if (is_exact_engine()) return a;
  const SpotDocument& d = ws_.document().doc();
  const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
  if (b.fingerprint.starts_with("synthetic:")) {
    a.state = gs::api::AbstractionFileState::kCached;
    a.label = "Synthetic";
    a.detail = "Buckets from the hand index (tests): nothing to build.";
    return a;
  }
  if (b.fingerprint.empty()) {
    a.label = "None";
    a.detail = "No card abstraction in the engine options: choose one above (Build needs one).";
    return a;
  }
  const auto presets = gs::api::abstraction_presets();
  const std::string preset = b.preset >= 0 ? presets[size_t(b.preset)].id : std::string();
  const gs::api::AbstractionCacheEntry e = gs::api::abstraction_cache_entry(b.fingerprint, preset);
  a.state = e.state;
  switch (e.state) {
    case gs::api::AbstractionFileState::kCached:
      a.label = "Cached";
      a.detail = e.path;
      break;
    case gs::api::AbstractionFileState::kBuilding:
      a.label = "Building";
      a.detail = "gsabs build --preset " + preset + " is running.";
      break;
    case gs::api::AbstractionFileState::kMissing:
      a.label = "Missing";
      if (!preset.empty()) {
        a.detail = "Run gsabs build --preset " + preset + (preset == "default" ? " (about 9 min, 3.7 GB)" : "");
        if (!presets[size_t(b.preset)].verified) a.detail += " (its fingerprint is unverified)";
      } else {
        a.detail = e.path.empty() ? "Not a valid fingerprint: " + b.fingerprint : "Not in the cache: " + e.path;
      }
      break;
  }
  return a;
}

std::string ThreeWayTabModel::engine_line() const {
  if (is_exact_engine())
    return ws_.engine_id() + ": exact 3-way DCFR (unabstracted; exact best-response exploitability)";
  return ws_.engine_id() + ": MCCFR over card buckets, three players (abstracted; values sampled)";
}

MetricDisplay three_way_metric_display() {
  return {"exploitability_pct", "Sampled exploitability", "% pot", true, true};
}

MetricDisplay three_way_metric_display(std::string_view engine_id) {
  if (engine_id == "mw3_postflop") return {"exploitability_pct", "Mean best-response gain", "% pot", true, true};
  return three_way_metric_display();
}

MetricDisplay ThreeWayTabModel::metric() const { return three_way_metric_display(ws_.engine_id()); }

std::string ThreeWayTabModel::target_label() const {
  if (is_exact_engine()) return "Target: exact mean best-response gain (% pot, NashConv / 3), lower is better";
  return "Target: sampled exploitability (% pot), lower is better; an upward-biased estimate";
}

std::vector<ThreeWayTabModel::InfoRow> ThreeWayTabModel::tree_rows() const {
  std::vector<InfoRow> rows;
  const JobModel& j = ws_.job();
  rows.push_back({"Engine", ws_.engine_id()});
  if (engine_listed(ws_.engine_id()) && spot_.readable) {
    // Once per spot and options (the view asks every tick).
    const gs::api::EngineOptions opts = ws_.build_options();
    const std::string key = ws_.engine_id() + "\n" + opts.engine_json + "\n" + ws_.document().doc().spot_json;
    if (key != est_key_) {
      est_key_ = key;
      est_text_.clear();
      const gs::api::Estimate e = gs::api::estimate(ws_.document().doc().spot_json, opts);
      if (e.status.ok()) {
        std::string per, boards_per;
        int64_t dec = 0;
        for (const auto& s : e.streets) {
          dec += s.decisions;
          per += (per.empty() ? "" : " / ") + NumberFormat::thousands(s.decisions);
          boards_per += (boards_per.empty() ? "" : " / ") + NumberFormat::thousands(s.boards);
        }
        if (is_exact_engine()) {
          est_text_ = NumberFormat::thousands(dec) + " decisions (" + per + "), boards " + boards_per + ", RAM " +
                      NumberFormat::bytes(e.bytes) + (e.fits_ram ? " (OK)" : " (exceeds " + NumberFormat::bytes(e.bytes_available) + ")");
        } else {
          est_text_ = NumberFormat::thousands(dec) + " decisions (" + per + "), store " + NumberFormat::bytes(e.bytes);
        }
      } else {
        est_text_ = "estimate failed: " + e.status.message;
      }
    }
    rows.push_back({"Tree", est_text_});
  }
  if (j.progress().memory_bytes) rows.push_back({"Memory", NumberFormat::bytes(j.progress().memory_bytes)});
  const JobModel::Stats st = j.stats();
  if (!st.samples.empty()) rows.push_back({"Traversals", st.samples});
  return rows;
}

std::vector<std::string> ThreeWayTabModel::capability_notes() const {
  if (is_exact_engine()) {
    return {"Exact: no card abstraction; every combo is solved individually with exact card removal.",
            "Turn and river spots fit easily; enable Compressed (c16) for ~2x less RAM on flops.",
            "Heads-up only, not here: runout reports, node locking, tree editing."};
  }
  return {"Abstracted: hands in a card bucket share a strategy; strategies and values are marked ≈.",
          "Values and the exploitability are sampled estimates.",
          "Heads-up only, not here: runout reports, node locking, tree editing, Solve This Flop Exactly."};
}

std::string ThreeWayTabModel::blocked_text() const {
  for (const Field& f : fields_)
    if (f.error) return f.label + ": " + f.message;
  if (diag_.starts_with("Error")) return diag_;
  return {};
}

}  // namespace gs::app
