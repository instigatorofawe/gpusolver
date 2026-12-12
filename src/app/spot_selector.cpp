#include "app/spot_selector.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <deque>
#include <map>

#include "app/live_seats.hpp"
#include "app/preflop.hpp"

namespace gs::app {

using gs::api::ActionKind;
using gs::api::NodeKind;

namespace {

std::string bb_text(double chips, double bb) {
  if (!(bb > 0)) return NumberFormat::fixed(chips, 0);
  std::string s = NumberFormat::fixed(chips / bb, 2);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = s.back() == '.';
    s.pop_back();
    if (dot) break;
  }
  return s;
}

std::string position_of(const gs::api::SeatVec& seats, int s) {
  if (s >= 0 && size_t(s) < seats.size()) {
    const auto& x = seats[size_t(s)];
    if (!x.role.empty()) return x.role;
    if (!x.id.empty()) return x.id;
  }
  return "Seat " + std::to_string(s);
}

std::string verb(const gs::api::Action& a, double bb) {
  switch (a.kind) {
    case ActionKind::kFold:
      return "folds";
    case ActionKind::kCheck:
      return "checks";
    case ActionKind::kCall:
      return a.label == "Limp" || a.label == "Complete" ? "limps" : "calls";
    case ActionKind::kBet:
    case ActionKind::kRaise:
      return "raises to " + bb_text(double(a.street_to), bb) + "bb";
    case ActionKind::kAllIn:
      return "goes all-in";
  }
  return "acts";
}

}  // namespace

std::string preflop_action_text(const gs::api::Action& a, double bb) {
  switch (a.kind) {
    case ActionKind::kFold:
      return "Fold";
    case ActionKind::kCheck:
      return "Check";
    case ActionKind::kCall:
      return a.label == "Limp" || a.label == "Complete" ? "Limp" : "Call";
    case ActionKind::kBet:
    case ActionKind::kRaise:
      return "Raise " + bb_text(double(a.street_to), bb);
    case ActionKind::kAllIn:
      return "All-in " + bb_text(double(a.street_to), bb);
  }
  return a.label;
}

SeatStrip build_seat_strip(const gs::api::NodeHeaderVec& line, const gs::api::NodeView& node, const ViewState& view,
                           double bb) {
  SeatStrip out;
  const auto& seats = node.seats;
  const int n = int(seats.size());
  if (n == 0) return out;
  const auto& h = node.header;
  // The seats' last actions on the line (decision headers before the node, with the action taken).
  std::vector<const gs::api::Action*> last(size_t(n), nullptr);
  std::vector<bool> folded(size_t(n), false), allin(size_t(n), false);
  std::string summary;
  for (const auto& x : line) {
    if (x.path == h.path) break;
    if (x.kind != NodeKind::kDecision || x.taken < 0 || size_t(x.taken) >= x.actions.size()) continue;
    if (x.actor < 0 || x.actor >= n) continue;
    const auto& a = x.actions[size_t(x.taken)];
    last[size_t(x.actor)] = &a;
    if (a.kind == ActionKind::kFold) folded[size_t(x.actor)] = true;
    if (a.kind == ActionKind::kAllIn) allin[size_t(x.actor)] = true;
    summary += (summary.empty() ? "" : ", ") + position_of(seats, x.actor) + " " + verb(a, bb);
  }
  const int actor = h.kind == NodeKind::kDecision ? h.actor : -1;
  const int shown = view.grid.resolve(actor);
  for (const int s : preflop_order(n)) {
    SeatChip c;
    c.seat = s;
    c.position = position_of(seats, s);
    if (!seats[size_t(s)].id.empty() && seats[size_t(s)].id != c.position) c.id = seats[size_t(s)].id;
    if (size_t(s) < h.stacks.size()) c.stack = bb_text(double(h.stacks[size_t(s)]), bb) + "bb";
    if (last[size_t(s)]) c.action = preflop_action_text(*last[size_t(s)], bb);
    // All-in from a blind or ante: no chips behind and no action of its own.
    const bool no_chips = size_t(s) < h.stacks.size() && h.stacks[size_t(s)] == 0;
    c.state = s == actor               ? SeatChip::State::kToAct
              : folded[size_t(s)]       ? SeatChip::State::kFolded
              : allin[size_t(s)] || (no_chips && !folded[size_t(s)]) ? SeatChip::State::kAllIn
              : last[size_t(s)]          ? SeatChip::State::kActed
                                         : SeatChip::State::kWaiting;
    c.selected = s == shown;
    // UA1: after the flop the two seats still in are shown prominently (the folded ones are dimmed).
    c.live = postflop_node(node) &&
             std::find(node.live_seats.begin(), node.live_seats.end(), s) != node.live_seats.end();
    c.command = s == actor ? "view.data:strategy" : "view.data:range:" + std::to_string(s);
    const std::string what = c.state == SeatChip::State::kToAct    ? "to act: show its strategy"
                             : c.state == SeatChip::State::kFolded ? "folded: show the range it folded with"
                                                                   : "show its range at this node";
    c.tip = c.position + (c.id.empty() ? "" : " (" + c.id + ")") + ", " + c.stack + " behind, " + what;
    out.seats.push_back(std::move(c));
  }
  out.pot = "Pot " + bb_text(double(h.pot), bb) + "bb";
  int live = 0;
  std::string live_names;
  for (int s = 0; s < n; ++s)
    if (!folded[size_t(s)]) {
      ++live;
      live_names += (live_names.empty() ? "" : " vs ") + position_of(seats, s);
    }
  // UA1: the street the node is on (a chance node: the street it deals; it carries the street it ends).
  const bool post = postflop_node(node);
  const std::string street = post ? std::string(street_word(h.street)) + ": " : std::string();
  switch (h.kind) {
    case NodeKind::kDecision:
      out.state = street + position_of(seats, actor) + " to act";
      break;
    case NodeKind::kChance: {
      const char* dealt = h.street == gs::api::Street::kPreflop ? "Flop"
                          : h.street == gs::api::Street::kFlop  ? "Turn"
                                                                : "River";
      out.state = std::string(dealt) + ": " + live_names;
      break;
    }
    case NodeKind::kTerminalFold:
      out.state = street + "Hand over: " + live_names + " wins";
      break;
    case NodeKind::kTerminalShowdown:
      out.state = post && live == 2 ? street + "Showdown: " + live_names
                                    : "All-in: " + std::to_string(live) + " players to showdown";
      break;
  }
  out.summary = (summary.empty() ? std::string("No action yet") : summary) + "; " + out.state;
  return out;
}

FlopRootPanel flop_root_panel(const gs::api::NodeView& node) {
  FlopRootPanel p;
  if (!flop_root_node(node)) return p;
  const auto& f = node.flags;
  std::string reason = f.postflop_reason;
  if (!reason.empty()) reason[0] = char(std::toupper(static_cast<unsigned char>(reason[0])));
  switch (f.postflop) {
    case gs::api::PostflopState::kAvailable:
      p.kind = FlopRootPanel::Kind::kDeal;
      p.text = "Deal the flop: pick three cards, or a random flop";
      break;
    case gs::api::PostflopState::kMultiway:
    case gs::api::PostflopState::kNoPostflop:
      p.kind = FlopRootPanel::Kind::kNoFlop;
      p.text = reason.empty() ? std::string("No postflop here") : reason;
      break;
    case gs::api::PostflopState::kAbstractionMissing:
      p.kind = FlopRootPanel::Kind::kAbstractionMissing;
      p.text = "Abstraction missing: postflop needs this solution's card abstraction file";
      break;
    case gs::api::PostflopState::kNone:
      break;
  }
  return p;
}

std::vector<SpotEntry> preflop_spot_list(const std::function<gs::api::LineResult(const std::string&)>& line_of,
                                         int max_raises, size_t max_nodes, const std::function<bool()>& cancelled,
                                         double big_blind) {
  static constexpr const char* kGroups[] = {
      "Unopened",       "Facing a limp",  "Raised after a limp",   "Facing an open",
      "Facing a 3-bet", "Facing a 4-bet", "Facing a 5-bet or more"};
  constexpr size_t kLimpRaised = 2, kFirstRaise = 3;  // group indices
  static constexpr const char* kRaise[] = {"open", "3-bet", "4-bet", "5-bet"};
  auto raise_name = [](size_t i) { return kRaise[std::min<size_t>(i, std::size(kRaise) - 1)]; };
  std::vector<std::vector<SpotEntry>> groups(std::size(kGroups));
  std::deque<std::string> todo{"-"};
  size_t queries = 0;
  while (!todo.empty() && queries < max_nodes) {
    if (cancelled && cancelled()) break;
    const std::string path = todo.front();
    todo.pop_front();
    const gs::api::LineResult r = line_of(path);
    ++queries;
    if (!r.status.ok() || r.nodes.empty()) continue;
    const auto& h = r.nodes.back();
    if (h.kind != NodeKind::kDecision) continue;
    // The line so far: who raised (in order), the first limp, calls of an all-in, cold calls.
    std::vector<int> raisers;
    std::vector<bool> raise_allin;
    std::vector<std::string> raise_size;  // MC21b: " 13bb" when the raise was one of several sizes, else 
    std::vector<int> allin_callers;  // called an all-in (push / fold overcalls): listed, unlike cold calls
    int limper = -1, calls = 0;
    for (size_t i = 0; i + 1 < r.nodes.size(); ++i) {
      const auto& x = r.nodes[i];
      if (x.kind != NodeKind::kDecision || x.taken < 0 || size_t(x.taken) >= x.actions.size()) continue;
      const auto& a = x.actions[size_t(x.taken)];
      if (a.kind == ActionKind::kRaise || a.kind == ActionKind::kBet || a.kind == ActionKind::kAllIn) {
        raisers.push_back(x.actor);
        raise_allin.push_back(a.kind == ActionKind::kAllIn);
        size_t sized = 0;
        for (const auto& y : x.actions) sized += y.kind == ActionKind::kRaise || y.kind == ActionKind::kBet ? 1 : 0;
        raise_size.push_back(big_blind > 0 && a.kind != ActionKind::kAllIn && sized > 1
                                 ? " " + bb_text(double(a.street_to), big_blind) + "bb"
                                 : std::string());
      } else if (a.kind == ActionKind::kCall || a.kind == ActionKind::kCheck) {
        if (raisers.empty() && limper < 0 && a.kind == ActionKind::kCall)
          limper = x.actor;
        else if (a.kind == ActionKind::kCall && !raise_allin.empty() && raise_allin.back())
          allin_callers.push_back(x.actor);
        else
          ++calls;
      }
    }
    if (calls > 0) continue;  // cold calls: not listed, not expanded
    // NodeHeaders carry no seat names: positions come from the seat order (spot_v2.md §3) and the node's
    // seat count (its stacks).
    const auto names = position_names(int(h.stacks.size()));
    auto pos = [&](int s) {
      return s >= 0 && size_t(s) < names.size() ? names[size_t(s)] : "Seat " + std::to_string(s);
    };
    SpotEntry e;
    e.path = path;
    e.actor = h.actor;
    e.raises = int(raisers.size());
    const std::string me = pos(h.actor);
    const size_t k = raisers.size();
    size_t g = 0;
    if (k == 0 && limper < 0) {
      g = 0;
      e.title = me + " first in";
    } else if (k == 0) {
      g = 1;
      e.title = me + " vs " + pos(limper) + " limp";
    } else if (limper >= 0) {
      // A limped pot that was raised: "SB vs BB raise over limp", "BB vs SB re-raise after limp",
      // "CO vs HJ raise over UTG limp".
      g = kLimpRaised;
      // The limper is named only when it is neither the actor nor the raiser faced.
      const std::string limp = limper == h.actor || limper == raisers.back() ? "limp" : pos(limper) + " limp";
      e.title = me + " vs " + pos(raisers.back()) + " " +
                (raise_allin.back() ? "all-in"
                 : k == 1           ? "raise"
                                    : "re-raise") +
                (k == 1 ? " over " : " after ") + limp;
    } else {
      g = std::min<size_t>(kFirstRaise + k - 1, std::size(kGroups) - 1);
      const std::string what = raise_allin.back() ? "all-in" : raise_name(k - 1) + raise_size.back();
      const bool reopened = std::find(raisers.begin(), raisers.end(), h.actor) != raisers.end();
      if (reopened || k == 1)
        e.title = me + " vs " + pos(raisers.back()) + " " + what;
      else {  // cold: name the line
        e.title = me + " vs " + pos(raisers.front()) + " " + (raise_allin.front() ? "all-in" : "open" + raise_size.front());
        for (size_t i = 1; i < k; ++i)
          e.title += ", " + pos(raisers[i]) + " " + (raise_allin[i] ? "all-in" : raise_name(i) + raise_size[i]);
      }
    }
    // Calls of the all-in so far: "BB vs BTN all-in, SB call" (the 3-way push / fold chart spots).
    for (const int c : allin_callers) e.title += ", " + pos(c) + " call";
    e.group = kGroups[g];
    groups[g].push_back(e);
    // Children: folds, raises and all-ins while under the cap, a first limp before any raise, and the first
    // call of an open all-in (push / fold: the seats behind face the all-in and the call). Calls of later
    // all-ins and second callers are left to the line view: their spots grow with every seat and are rarely
    // studied.
    const bool facing_allin = k == 1 && raise_allin.back() && allin_callers.empty();
    for (const auto& a : h.actions) {
      const bool raise = a.kind == ActionKind::kRaise || a.kind == ActionKind::kBet || a.kind == ActionKind::kAllIn;
      const bool limp = a.kind == ActionKind::kCall && raisers.empty() && limper < 0;
      const bool call_allin = a.kind == ActionKind::kCall && facing_allin;
      if (a.kind == ActionKind::kFold || (raise && int(k) < max_raises) || limp || call_allin)
        todo.push_back(path == "-" ? a.token : path + "/" + a.token);
    }
  }
  std::vector<SpotEntry> out;
  for (auto& g : groups)
    for (auto& e : g) out.push_back(std::move(e));
  return out;
}

}  // namespace gs::app
