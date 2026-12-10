#include "app/live_seats.hpp"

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

std::vector<int> panel_seats(const gs::api::NodeView& n) {
  if (postflop_node(n) && has_live_pair(n)) return {n.live_seats[0], n.live_seats[1]};
  std::vector<int> all(n.seats.size());
  for (size_t s = 0; s < all.size(); ++s) all[s] = int(s);
  return all;
}

gs::api::NodeView two_seat_view(const gs::api::NodeView& n) {
  if (!has_live_pair(n)) return n;
  return gs::api::live_seat_view(n);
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
