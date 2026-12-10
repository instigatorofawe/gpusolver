// N-seat pot settlement (gs_poker; docs/design/mc2.md §4). The rules are stated in showdown.hpp.
#include "gpusolver/showdown.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>

namespace gs {

std::string RakeRule::validate() const {
  if (!(rate >= 0.0 && rate <= 1.0)) return "rake rate must be in [0, 1]";
  if (!(cap >= 0.0)) return "rake cap must be >= 0 (+infinity = uncapped)";
  if (num_tiers < 0 || num_tiers > kMaxRakeTiers) return "rake tiers: at most 10";
  int prev = 0;
  for (int i = 0; i < num_tiers; ++i) {
    const RakeTier& t = tiers[size_t(i)];
    if (t.players_gte <= prev) return "rake tiers must be strictly ascending in players_gte >= 1";
    if (!(t.cap >= 0.0)) return "rake tier caps must be >= 0";
    prev = t.players_gte;
  }
  return {};
}

bool RakeRule::raked() const {
  if (!(rate > 0.0)) return false;
  if (cap > 0.0) return true;
  for (int i = 0; i < num_tiers; ++i)
    if (tiers[size_t(i)].cap > 0.0) return true;
  return false;
}

double RakeRule::cap_for(int dealt, int saw_flop) const {
  const int count = tier_by == RakeTierBy::kDealt ? dealt : saw_flop;
  double c = cap;
  for (int i = 0; i < num_tiers; ++i)
    if (tiers[size_t(i)].players_gte <= count) c = tiers[size_t(i)].cap;
  return c;
}

Pots build_pots(const PotInput& in) {
  const int n = in.num_seats;
  assert(n >= 1 && n <= kMaxSeats);
  const SeatMask all = (SeatMask{1} << n) - 1;
  const SeatMask live = all & ~in.folded;
  assert(live != 0);

  Pots p;
  auto add = [&p](Chips amount, SeatMask eligible) {
    if (p.count > 0 && p.pots[size_t(p.count - 1)].eligible == eligible) {
      p.pots[size_t(p.count - 1)].amount += amount;
    } else {
      p.pots[size_t(p.count)] = Pot{amount, eligible};
      ++p.count;
    }
  };

  Chips dead = 0;
  for (int s = 0; s < n; ++s) {
    assert(in.committed[size_t(s)] >= 0 && in.dead[size_t(s)] >= 0);
    dead += in.dead[size_t(s)];
  }
  if (dead > 0) add(dead, live);

  // Distinct commitment levels, ascending (n <= 10: insertion sort).
  std::array<Chips, kMaxSeats> levels{};
  int nl = 0;
  for (int s = 0; s < n; ++s) {
    const Chips c = in.committed[size_t(s)];
    if (c <= 0) continue;
    int i = nl;
    bool dup = false;
    for (int k = 0; k < nl; ++k) dup |= levels[size_t(k)] == c;
    if (dup) continue;
    while (i > 0 && levels[size_t(i - 1)] > c) {
      levels[size_t(i)] = levels[size_t(i - 1)];
      --i;
    }
    levels[size_t(i)] = c;
    ++nl;
  }

  Chips prev = 0;
  for (int l = 0; l < nl; ++l) {
    const Chips top = levels[size_t(l)];
    Chips amount = 0;
    SeatMask payers = 0, eligible = 0;
    for (int s = 0; s < n; ++s) {
      const Chips c = in.committed[size_t(s)];
      if (c <= prev) continue;
      amount += std::min(c, top) - prev;
      payers |= SeatMask{1} << s;
      if (c >= top && (live >> s & 1)) eligible |= SeatMask{1} << s;
    }
    prev = top;
    if (std::popcount(payers) == 1 && (payers & live)) {
      p.returned[size_t(std::countr_zero(payers))] += amount;  // uncalled
    } else if (eligible == 0) {
      // Only folded seats reached this layer (not possible with legal betting): it joins the pot below.
      if (p.count > 0)
        p.pots[size_t(p.count - 1)].amount += amount;
      else
        add(amount, live);
    } else {
      add(amount, eligible);
    }
  }
  for (int i = 0; i < p.count; ++i) p.total += p.pots[size_t(i)].amount;
  return p;
}

Settlement settle_pots(const PotInput& in, std::span<const HandRank> ranks, const RakeRule& rake) {
  const int n = in.num_seats;
  const SeatMask live = ((SeatMask{1} << n) - 1) & ~in.folded;
  assert(in.odd_chip_unit >= 1);
  const bool showdown = std::popcount(live) >= 2;
  assert(!showdown || ranks.size() >= size_t(n));

  Settlement out;
  out.pots = build_pots(in);
  const Pots& pots = out.pots;
  for (int s = 0; s < n; ++s) out.won[size_t(s)] = pots.returned[size_t(s)];

  std::array<SeatMask, kMaxSeats + 1> winners{};
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    SeatMask w = pot.eligible;
    if (showdown) {
      HandRank best = 0;
      w = 0;
      for (SeatMask m = pot.eligible; m; m &= m - 1) {
        const int s = std::countr_zero(m);
        const HandRank r = ranks[size_t(s)];
        if (r > best) {
          best = r;
          w = 0;
        }
        if (r == best) w |= SeatMask{1} << s;
      }
    }
    winners[size_t(i)] = w;
    const Chips k = std::popcount(w);
    const Chips u = in.odd_chip_unit;
    const Chips units = pot.amount / u, below_unit = pot.amount % u;
    const Chips share = (units / k) * u;
    Chips odd = units % k;
    for (SeatMask m = w; m; m &= m - 1) {
      const int s = std::countr_zero(m);
      out.won[size_t(s)] += share;
      if (odd > 0) {
        out.won[size_t(s)] += u;
        --odd;
      }
    }
    out.won[size_t(std::countr_zero(w))] += below_unit;
  }

  // players_saw_flop is read only by kSawFlop cap tiers; a caller that leaves it at 0 would silently get the
  // base cap, so check it there: every seat live at the terminal saw the flop, and no more than were dealt.
  assert(!in.saw_flop || rake.tier_by != RakeTierBy::kSawFlop || rake.num_tiers == 0 ||
         (in.players_saw_flop >= std::popcount(live) && in.players_saw_flop <= n));
  if (rake.raked() && (in.saw_flop || !rake.no_flop_no_drop) && pots.total > 0) {
    const double total = double(pots.total);
    // A pot that ends before the flop was seen by no one: tiers by saw_flop count 0, so no tier applies and `cap`
    // does (spot_v2.md §4); whatever players_saw_flop holds then is not read.
    const double r = std::min(rake.rate * total, rake.cap_for(n, in.saw_flop ? in.players_saw_flop : 0));
    if (r > 0.0) {
      out.rake = r;
      for (int i = 0; i < pots.count; ++i) {
        const SeatMask w = winners[size_t(i)];
        const double each = r * (double(pots.pots[size_t(i)].amount) / total) / double(std::popcount(w));
        for (SeatMask m = w; m; m &= m - 1) out.rake_paid[size_t(std::countr_zero(m))] += each;
      }
    }
  }

  for (int s = 0; s < n; ++s)
    out.net[size_t(s)] =
        double(out.won[size_t(s)] - in.committed[size_t(s)] - in.dead[size_t(s)]) - out.rake_paid[size_t(s)];
  return out;
}

}  // namespace gs
