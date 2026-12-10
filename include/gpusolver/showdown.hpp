// N-seat pot settlement: main and side pots, ties, odd chips, rake (gs_poker; docs/design/mc2.md §4,
// mccfr.md §2.3, spot_v2.md §4).
//
// One function settles any terminal of a hand of 2 to kMaxSeats seats: a fold terminal (one live seat left)
// or a showdown (two or more live seats, each with a HandRank). Seats are indexed in the spot's seat order,
// which is the postflop action order (spot_v2.md §3); odd chips go to the winners in that order.
//
// Chips are integers (preflop-rooted spots use integer chips, spot_v2.md §4); the rake is a real number of
// chips, as in the heads-up engine (rake.md §1: min(rate x pot, cap), no rounding), so a heads-up pot
// settles here exactly as the HU engine values it.
//
// Rules, in order:
//  1. Pots. Every seat's `committed` (blinds and bets, every street) is layered at the distinct commitment
//     levels; a layer goes to the live (not folded) seats that reached its top. Consecutive layers with the
//     same eligible seats are one pot. `dead` money (antes) is never part of a bet: it joins the main pot,
//     which every live seat may win, and is never returned. Antes are not layered: a seat all-in for part of
//     its ante still contests every ante (right for a big-blind ante; for per-seat antes standard side-pot
//     treatment would cap its share, an open question in mc2.md §7). A layer only one live seat paid into
//     (and no other seat) is uncalled and is returned to it (never raked). A layer no live seat reached (only
//     folded seats paid into it; cannot happen with legal betting) joins the pot below it.
//  2. Winners of a pot: its eligible seats with the highest rank (all of them on a tie). With one live seat
//     the ranks are not read.
//  3. Odd chips: a pot of A chips shared by k winners gives each floor(A / (k u)) units of u =
//     `odd_chip_unit` chips; the remaining (A / u) mod k units go one each to the first winners in seat
//     order, and any remainder below one unit to the first winner.
//  4. Rake: applied when RakeRule::raked(), and the board was dealt (`saw_flop`) or no_flop_no_drop is off.
//     Rakeable pot P = every chip in the pots (dead money included, returned chips excluded). Rake
//     R = min(rate x P, cap), the cap chosen by RakeRule::cap_for. Each pot pays R in proportion to its size,
//     and a pot's rake is shared equally by its winners (heads-up: the winner pays R, a split pays R/2 each).
//  5. Utility of seat s: net[s] = won[s] - committed[s] - dead[s] - rake_paid[s]; sum over seats = -R.
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <string>

#include "gpusolver/hand_eval.hpp"

namespace gs {

inline constexpr int kMaxSeats = 10;
using Chips = int64_t;
using SeatMask = uint32_t;  // bit s = seat s

// Rake structure (gs.spot/2 game.rake; spot_v2.md §4). rate is a fraction (gs.spot/2 pct / 100). A cap of
// +infinity is uncapped; a zero cap is no rake (the HU engine's rule, rake.md §1).
// Cap tiers (gs.spot/2 cap_tiers, UA5; spot::rake_rule parses them): tiers ascending in players_gte; the last
// tier whose players_gte is at most the player count (players dealt in, or players who saw the flop) replaces
// `cap`; with no such tier `cap` applies. A pot that ends before the flop (raked only when no_flop_no_drop is off)
// was seen by no one: by saw_flop it counts 0, so `cap` applies; by dealt it counts the players dealt in.
enum class RakeTierBy : uint8_t { kDealt, kSawFlop };
struct RakeTier {
  int players_gte = 0;
  double cap = 0;
};
inline constexpr int kMaxRakeTiers = 10;

struct RakeRule {
  double rate = 0;
  double cap = std::numeric_limits<double>::infinity();
  bool no_flop_no_drop = true;
  RakeTierBy tier_by = RakeTierBy::kDealt;
  int num_tiers = 0;
  std::array<RakeTier, kMaxRakeTiers> tiers{};

  // Empty if the rule is usable, else the reason (rate in [0, 1], caps >= 0 and not NaN, tiers strictly
  // ascending in players_gte >= 1, num_tiers in [0, kMaxRakeTiers]).
  std::string validate() const;
  // Some terminal can be raked: rate > 0 and `cap` or some tier cap > 0.
  bool raked() const;
  // The cap for a hand with `dealt` players dealt in, `saw_flop` of whom saw the flop.
  double cap_for(int dealt, int saw_flop) const;
};

// The money of one terminal. committed[s]: chips seat s put into bets (blinds included), all streets;
// dead[s]: its antes. players_saw_flop is read only for cap tiers counted by kSawFlop, and only when saw_flop
// (it must then be at least the live seats and at most num_seats, assert in settle_pots); without a flop the count
// is 0.
struct PotInput {
  int num_seats = 0;
  std::array<Chips, kMaxSeats> committed{};
  std::array<Chips, kMaxSeats> dead{};
  SeatMask folded = 0;
  bool saw_flop = false;  // a board was dealt (a flop root was reached, or an all-in ran the board out)
  int players_saw_flop = 0;
  Chips odd_chip_unit = 1;
};

struct Pot {
  Chips amount = 0;
  SeatMask eligible = 0;  // live seats that may win it
};

struct Pots {
  int count = 0;                            // pots, main first
  std::array<Pot, kMaxSeats + 1> pots{};    // + 1: a dead-money pot below every live commitment
  std::array<Chips, kMaxSeats> returned{};  // uncalled chips returned per seat
  Chips total = 0;                          // chips in the pots (dead included, returned excluded)
};

struct Settlement {
  std::array<Chips, kMaxSeats> won{};  // chips received (pots won and returned chips), before rake
  std::array<double, kMaxSeats> rake_paid{};
  std::array<double, kMaxSeats> net{};  // the seat's utility in chips
  double rake = 0;
  Pots pots;
};

// Pot construction alone (rule 1). Preconditions (assert): 1 <= num_seats <= kMaxSeats, amounts >= 0,
// at least one live seat, odd_chip_unit >= 1.
Pots build_pots(const PotInput& in);

// Settles a terminal (rules 1-5). ranks[s] is read for live seats when two or more are live; ranks.size()
// >= num_seats then. Allocation-free.
Settlement settle_pots(const PotInput& in, std::span<const HandRank> ranks, const RakeRule& rake);

}  // namespace gs
