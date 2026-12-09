#include "app/line_view.hpp"

#include <algorithm>
#include <cmath>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"
#include "app/node_lock.hpp"
#include "app/pk_cards.hpp"
#include "app/runouts_model.hpp"

namespace gs::app {

using gs::api::ActionKind;
using gs::api::NodeKind;

std::string action_label(const gs::api::Action& a, const NumberFormat& f) {
  const char* name = nullptr;
  switch (a.kind) {
    case ActionKind::kFold:
    case ActionKind::kCheck:
    case ActionKind::kCall:
      return a.label;
    case ActionKind::kBet:
      name = "Bet";
      break;
    case ActionKind::kRaise:
      name = "Raise to";
      break;
    case ActionKind::kAllIn:
      name = "All-in";
      break;
  }
  switch (f.units) {
    case Units::kChips:
      return a.label;
    case Units::kPotPercent:
      return std::string(name) + " " + std::to_string(int(std::lround(a.pot_fraction * 100))) + "%";
    case Units::kBigBlinds:
      return std::string(name) + " " + f.amount(double(a.street_to), 0);
  }
  return a.label;
}

namespace {
bool sized(const gs::api::Action& a) {
  return a.kind == ActionKind::kBet || a.kind == ActionKind::kRaise || a.kind == ActionKind::kAllIn;
}
}  // namespace

std::string pot_share_text(const gs::api::Action& a) {
  if (!sized(a)) return "";
  std::string s = NumberFormat::fixed(a.pot_fraction * 100, 1);
  if (s.ends_with(".0")) s.resize(s.size() - 2);
  return s + "%";
}

std::string sized_action_label(const gs::api::Action& a, const NumberFormat& f) {
  std::string l = action_label(a, f);
  if (sized(a) && f.units != Units::kPotPercent) l += " (" + pot_share_text(a) + ")";
  return l;
}

std::string action_help(const gs::api::Action& a, const NumberFormat& f) {
  if (a.kind != ActionKind::kBet && a.kind != ActionKind::kRaise && a.kind != ActionKind::kAllIn) return a.label;
  NumberFormat chips = f;
  chips.units = Units::kChips;
  return a.label + " · " + std::to_string(int(std::lround(a.pot_fraction * 100))) + "% pot · " +
         chips.amount(double(a.total_commit), 0) + " total";
}

std::string seat_name(const gs::api::SeatVec& seats, int seat) {
  if (seat >= 0 && size_t(seat) < seats.size()) {
    const auto& s = seats[size_t(seat)];
    if (!s.role.empty()) return s.role;
    if (!s.id.empty()) return s.id;
  }
  return "Seat " + std::to_string(seat);
}

namespace {

std::string seat_full_name(const gs::api::SeatVec& seats, int seat) {
  if (seat >= 0 && size_t(seat) < seats.size()) {
    const auto& s = seats[size_t(seat)];
    if (!s.role.empty() && !s.id.empty() && s.role != s.id) return s.role + " (" + s.id + ")";
  }
  return seat_name(seats, seat);
}

// The last card of the deal step that ends `path`, or -1.
int last_dealt(const std::string& path) {
  const auto steps = parse_path(path);
  if (!steps || steps->empty() || steps->back().kind != PathStep::Kind::kDeal || steps->back().cards.empty())
    return -1;
  return steps->back().cards.back();
}

// The last card of the k-th deal step of `path` (0-based), or -1.
int nth_deal(const std::string& path, int k) {
  const auto steps = parse_path(path);
  if (!steps) return -1;
  int i = 0;
  for (const auto& s : *steps)
    if (s.kind == PathStep::Kind::kDeal) {
      if (i == k) return s.cards.empty() ? -1 : s.cards.back();
      ++i;
    }
  return -1;
}

int deal_count(const std::string& path) {
  const auto steps = parse_path(path);
  if (!steps) return 0;
  int n = 0;
  for (const auto& s : *steps) n += s.kind == PathStep::Kind::kDeal;
  return n;
}

std::string prefix_path(std::string_view p, size_t n_steps) {
  if (n_steps == 0 || p.empty() || p == "-") return "-";
  size_t pos = 0, seen = 0;
  while (pos < p.size()) {
    const size_t slash = p.find('/', pos);
    const size_t end = slash == std::string_view::npos ? p.size() : slash;
    if (end > pos) {
      ++seen;
      if (seen == n_steps) return std::string(p.substr(0, end));
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }
  return std::string(p);
}

size_t count_path_steps(std::string_view p) {
  if (p.empty() || p == "-") return 0;
  size_t pos = 0, n = 0;
  while (pos < p.size()) {
    const size_t slash = p.find('/', pos);
    const size_t end = slash == std::string_view::npos ? p.size() : slash;
    if (end > pos) ++n;
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }
  return n;
}

// `only` (UA1): the seats to list (the two live seats at a postflop node); nullptr = every seat.
std::string stacks_text(const gs::api::NodeHeader& h, const gs::api::SeatVec& seats, const NumberFormat& f,
                        const std::vector<int>* only = nullptr) {
  std::string out;
  for (size_t i = 0; i < h.stacks.size(); ++i) {
    if (only && std::find(only->begin(), only->end(), int(i)) == only->end()) continue;
    if (!out.empty()) out += " / ";
    out += seat_name(seats, int(i)) + " " + f.amount(double(h.stacks[i]), double(h.pot));
  }
  return out;
}

}  // namespace

std::vector<LineBox> build_line(const gs::api::NodeHeaderVec& line, const LineOptions& o) {
  std::vector<LineBox> out;
  out.reserve(line.size());
  // MC7: no Pio ids in a preflop-rooted or N-seat tree (node_paths.md §8).
  const bool pio_ids = (o.seats.empty() || o.seats.size() == 2) &&
                       (line.empty() || line.front().street != gs::api::Street::kPreflop);
  for (size_t i = 0; i < line.size(); ++i) {
    const auto& h = line[i];
    LineBox b;
    b.path = h.path;
    b.pio_id = !h.pio_id.empty() ? h.pio_id : pio_ids ? pio_node_id(h.path) : std::string();
    b.current = i + 1 == line.size();
    b.line_freq = h.line_freq;
    b.line_freq_text = format_line_freq(h.line_freq);
    if (o.locks && !o.locks->empty()) {
      const std::string box_res =
          o.resolved_path.empty() ? std::string{} : prefix_path(o.resolved_path, count_path_steps(b.path));
      const LineBoxLockState ls = line_box_lock_state(*o.locks, b.path, box_res);
      b.locked = ls.locked_here;
      b.subtree_locked = ls.subtree_locked;
    }
    const std::string pot = o.format.amount(double(h.pot), double(h.pot));
    b.help = b.pio_id + "  ·  pot " + pot + "  ·  stacks " + stacks_text(h, o.seats, o.format);
    if (!b.line_freq_text.empty()) b.help += "  ·  line " + b.line_freq_text;
    switch (h.kind) {
      case NodeKind::kDecision: {
        b.kind = LineBox::Kind::kDecision;
        b.title = seat_name(o.seats, h.actor) + " " + pot;
        const auto colors = o.palette.colors(h.actions);
        std::string desc;
        for (const int a : band_permutation(h.actions, o.band_order)) {
          LineItem it;
          it.action = a;
          it.label = sized_action_label(h.actions[size_t(a)], o.format);
          it.help = action_help(h.actions[size_t(a)], o.format);
          it.taken = !b.current && h.taken == a;
          it.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
          if (size_t(a) < h.action_freq.size()) {
            it.freq = h.action_freq[size_t(a)];
            it.freq_text = NumberFormat::percent(it.freq, 0);
          }
          desc += (desc.empty() ? "" : ", ") + it.label + (it.freq_text.empty() ? "" : " " + it.freq_text) +
                  (it.taken ? " (taken)" : "");
          b.items.push_back(std::move(it));
        }
        b.description = b.title + (desc.empty() ? "" : ": " + desc);
        break;
      }
      case NodeKind::kChance: {
        b.kind = LineBox::Kind::kChance;
        b.title = h.street == gs::api::Street::kFlop      ? "TURN"
                  : h.street == gs::api::Street::kTurn    ? "RIVER"
                  : h.street == gs::api::Street::kPreflop ? "FLOP"
                                                          : "DEAL";
        const std::string street = h.street == gs::api::Street::kFlop      ? "Turn"
                                   : h.street == gs::api::Street::kTurn    ? "River"
                                   : h.street == gs::api::Street::kPreflop ? "Flop"
                                                                           : "Deal";
        // UA1: the flop root of a preflop-rooted tree deals three cards in one step ("DQsJh2h").
        if (i + 1 < line.size()) {
          const auto steps = parse_path(line[i + 1].path);
          if (steps && !steps->empty() && steps->back().kind == PathStep::Kind::kDeal && steps->back().cards.size() == 3) {
            b.cards = steps->back().cards;
            for (const int c : b.cards) b.card += card_face(c);
            b.description = street + " " + b.card;
            break;
          }
        }
        if (i + 1 < line.size()) {
          int card = last_dealt(line[i + 1].path);
          if (card < 0 && line[i + 1].board.size() > h.board.size()) card = line[i + 1].board.back();
          if (card >= 0) {
            b.card = card_name(card);
            b.card_index = card;
            if (!o.resolved_path.empty()) {
              const int solved = nth_deal(o.resolved_path, deal_count(line[i + 1].path) - 1);
              if (solved >= 0 && solved != card) b.solved_as = card_name(solved);
            }
            b.description = street + " " + card_face(card);
            if (b.isomorphic()) b.description += ", solved as " + card_face(*parse_card(b.solved_as));
          }
        }
        if (b.card_index >= 0) b.cards = {b.card_index};
        if (b.card.empty()) b.description = street + (h.street == gs::api::Street::kPreflop ? ": choose three cards" : ": choose a card");
        break;
      }
      case NodeKind::kTerminalFold:
        b.kind = LineBox::Kind::kFold;
        b.title = "FOLD";
        b.description = "Fold, pot " + pot;
        break;
      case NodeKind::kTerminalShowdown:
        b.kind = LineBox::Kind::kShowdown;
        b.title = "SHOWDOWN";
        b.description = "Showdown, pot " + pot;
        break;
    }
    out.push_back(std::move(b));
  }
  return out;
}

std::string rebranch_path(const gs::api::NodeHeaderVec& line, size_t box, int action) {
  if (box >= line.size()) return {};
  const auto& h = line[box];
  if (action < 0 || size_t(action) >= h.actions.size()) return {};
  const std::string& t = h.actions[size_t(action)].token;
  return h.path.empty() || h.path == "-" ? t : h.path + "/" + t;
}

NodePanel build_node_panel(const gs::api::NodeView& n, const NumberFormat& f, NodeIdForm form) {
  NodePanel p;
  const auto& h = n.header;
  p.node_id = form == NodeIdForm::kPio && !h.pio_id.empty()
                  ? h.pio_id
                  : display_node_id(h.path, form, has_pio_ids(h.path, h.street, n.seats.size()));
  for (size_t i = 0; i < h.board.size(); ++i) p.board += (i ? " " : "") + card_name(h.board[i]);
  p.pot = f.amount(double(h.pot), double(h.pot));
  const std::vector<int> listed = panel_seats(n);  // UA1: the two live seats at a postflop node
  p.stacks = stacks_text(h, n.seats, f, &listed);
  switch (h.kind) {
    case NodeKind::kDecision:
      p.to_act = seat_full_name(n.seats, h.actor) + " to act";
      break;
    case NodeKind::kChance:
      p.to_act = h.street == gs::api::Street::kPreflop ? "Flop"
                 : h.street == gs::api::Street::kFlop  ? "Turn card"
                                                       : "River card";
      break;
    case NodeKind::kTerminalFold:
      p.to_act = "Fold";
      break;
    case NodeKind::kTerminalShowdown:
      p.to_act = "Showdown";
      break;
  }
  const bool have_values = !n.ev.empty() || !n.seat_ev.empty();
  for (const int si : listed) {
    const size_t s = size_t(si);
    SeatValues v;
    v.name = seat_full_name(n.seats, int(s));
    v.acting = h.kind == NodeKind::kDecision && h.actor == int(s);
    const RangeSummary sum = range_summary(n, int(s));
    const double combos = s < n.seat_combos.size() ? n.seat_combos[s] : sum.combos;
    v.combos = NumberFormat::fixed(combos, 1) + " combos";
    const std::optional<double> ev = s < n.seat_ev.size() ? std::optional<double>(n.seat_ev[s]) : sum.ev;
    const std::optional<double> eq =
        s < n.seat_equity.size() ? std::optional<double>(n.seat_equity[s]) : sum.equity;
    const std::optional<double> eqr = s < n.seat_eqr.size() ? std::optional<double>(n.seat_eqr[s]) : sum.eqr;
    // MC19: with the range's standard error (an upper bound, hand_math.hpp) when the node serves errors.
    if (ev && std::isfinite(*ev)) v.ev = "EV " + f.ev_pm(*ev, sum.ev_se, double(h.pot));
    if (eq && std::isfinite(*eq)) v.equity = "Eq " + NumberFormat::percent(*eq);
    if (eqr && std::isfinite(*eqr)) v.eqr = "EQR " + NumberFormat::percent(*eqr, 0);
    p.seats.push_back(std::move(v));
  }
  p.values_stale = n.values_stale;
  if (n.iteration == 0)
    p.values_note = "not solved";
  else if (have_values || n.values_iteration > 0) {
    p.values_note = "values @ it " + std::to_string(n.values_iteration);
    if (n.values_stale) p.values_note += " (stale)";
    if (n.values_estimated) p.values_note += " ≈ estimated";
  }
  return p;
}

}  // namespace gs::app
