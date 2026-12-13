#include "app/live_seats.hpp"

#include <algorithm>

#include "gpusolver/api/poker.hpp"

namespace gs::app {

using gs::api::NodeKind;
using gs::api::Street;

bool flop_root_header(const gs::api::NodeHeader& h) {
  return h.kind == NodeKind::kChance && h.street == Street::kPreflop;
}

bool flop_root_node(const gs::api::NodeView& n) { return n.status.ok() && flop_root_header(n.header); }

bool postflop_node(const gs::api::NodeView& n) { return n.status.ok() && n.header.street != Street::kPreflop; }

bool has_live_pair(const gs::api::NodeView& n) {
  if (!n.status.ok() || n.live_seats.size() != 2) return false;
  if (n.flags.pot_players > 2) return false;  // MC14: two left in a three-way pot (a folded hand's cards are dead)
  const int a = n.live_seats[0], b = n.live_seats[1];
  if (a < 0 || b < 0 || a == b || size_t(a) >= n.seats.size() || size_t(b) >= n.seats.size()) return false;
  return n.seats.size() > 2 || a != 0 || b != 1;
}

bool three_way_pot(const gs::api::NodeView& n) { return postflop_node(n) && n.flags.pot_players > 2; }

std::vector<int> pot_seat_list(const gs::api::NodeView& n) {
  if (!three_way_pot(n)) return {};
  std::vector<int> out;
  for (const int32_t s : n.pot_seats)
    if (s >= 0 && size_t(s) < n.seats.size() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  if (out.size() == 3) return out;
  if (n.seats.size() == 3) return {0, 1, 2};  // a standalone 3-way solve that does not fill pot_seats
  // Older files (no pot seats in a pot of three among more seats): none known, every seat is listed (MC14).
  return {};
}

bool folded_in_pot(const gs::api::NodeView& n, int seat) {
  const std::vector<int> pot = pot_seat_list(n);
  if (std::find(pot.begin(), pot.end(), seat) == pot.end()) return false;
  return std::find(n.live_seats.begin(), n.live_seats.end(), seat) == n.live_seats.end();
}

std::vector<int> panel_seats(const gs::api::NodeView& n) {
  if (std::vector<int> pot = pot_seat_list(n); !pot.empty()) return pot;  // UA4: the three seats of the pot
  if (postflop_node(n) && has_live_pair(n)) return {n.live_seats[0], n.live_seats[1]};
  std::vector<int> all(n.seats.size());
  for (size_t s = 0; s < all.size(); ++s) all[s] = int(s);
  return all;
}

gs::api::NodeView two_seat_view(const gs::api::NodeView& n) {
  if (!has_live_pair(n)) return n;
  return gs::api::live_seat_view(n);
}

namespace {

template <class V>
void slice_combo_rows(V& v, const std::vector<int>& seats, size_t total_seats) {
  constexpr size_t kN = size_t(gs::api::kNumCombos);
  if (v.empty() || v.size() != total_seats * kN) return;
  V out;
  out.reserve(seats.size() * kN);
  for (int s : seats)
    out.insert(out.end(), v.begin() + std::ptrdiff_t(s) * std::ptrdiff_t(kN),
               v.begin() + std::ptrdiff_t(s + 1) * std::ptrdiff_t(kN));
  v = std::move(out);
}

template <class V>
void slice_seat_entries(V& v, const std::vector<int>& seats, size_t total_seats) {
  if (v.size() != total_seats) return;
  V out;
  out.reserve(seats.size());
  for (int s : seats) out.push_back(v[size_t(s)]);
  v = std::move(out);
}

int32_t seat_row_of(int32_t seat, const std::vector<int>& seats) {
  for (size_t i = 0; i < seats.size(); ++i)
    if (seats[i] == seat) return int32_t(i);
  return -1;
}

}  // namespace

gs::api::NodeView three_seat_pot_view(const gs::api::NodeView& n) {
  const std::vector<int> pot = pot_seat_list(n);
  const size_t total = n.seats.size();
  if (!n.status.ok() || pot.size() != 3 || total < 3) return n;
  if (total == 3 && pot[0] == 0 && pot[1] == 1 && pot[2] == 2) return n;
  gs::api::NodeView v = n;
  v.seats = {n.seats[size_t(pot[0])], n.seats[size_t(pot[1])], n.seats[size_t(pot[2])]};
  slice_combo_rows(v.present, pot, total);
  slice_combo_rows(v.reach, pot, total);
  slice_combo_rows(v.ev, pot, total);
  slice_combo_rows(v.ev_se, pot, total);
  slice_combo_rows(v.equity, pot, total);
  slice_combo_rows(v.eqr, pot, total);
  slice_combo_rows(v.matchups, pot, total);
  slice_seat_entries(v.seat_combos, pot, total);
  slice_seat_entries(v.seat_ev, pot, total);
  slice_seat_entries(v.seat_equity, pot, total);
  slice_seat_entries(v.seat_eqr, pot, total);
  slice_seat_entries(v.header.stacks, pot, total);
  slice_seat_entries(v.header.committed, pot, total);
  if (v.header.actor >= 0) v.header.actor = seat_row_of(v.header.actor, pot);
  for (gs::api::Action& a : v.header.actions) a.seat = seat_row_of(a.seat, pot);
  gs::api::I32Vec mapped_live;
  mapped_live.reserve(n.live_seats.size());
  for (int32_t s : n.live_seats)
    if (const int32_t r = seat_row_of(s, pot); r >= 0) mapped_live.push_back(r);
  v.live_seats = std::move(mapped_live);
  v.pot_seats = {0, 1, 2};
  return v;
}

int live_row(const gs::api::NodeView& n, int seat) {
  if (!has_live_pair(n)) return seat;
  for (int r = 0; r < 2; ++r)
    if (n.live_seats[size_t(r)] == seat) return r;
  return -1;
}

std::string node_badge(const gs::api::NodeView& n) {
  if (!n.status.ok()) return {};
  std::string b;
  if (n.flags.abstracted) b = "≈ abstracted";
  if (n.values_estimated) b += std::string(b.empty() ? "" : " · ") + "≈ estimates (sampled)";
  // MC14: a three-way pot, also after a postflop fold (the heads-up views fall back to every seat there).
  if (n.flags.pot_players > 2) b += std::string(b.empty() ? "" : " · ") + "3-way pot";
  return b;
}

std::string heads_up_only_reason(const gs::api::NodeView& n, std::string_view view_name) {
  if (!three_way_pot(n)) return {};
  return std::string(view_name) + " is for heads-up pots: this node is in a 3-way pot" +
         (n.live_seats.size() == 2 ? " (a folded hand's cards stay dead, so it is no heads-up pot)." : ".");
}

std::string heads_up_only_suffix(const gs::api::NodeView& n) {
  return three_way_pot(n) ? " (heads-up pots only)" : std::string();
}

const char* street_word(Street s) {
  switch (s) {
    case Street::kPreflop: return "Preflop";
    case Street::kFlop: return "Flop";
    case Street::kTurn: return "Turn";
    case Street::kRiver: return "River";
  }
  return "";
}

}  // namespace gs::app
