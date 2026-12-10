// UA1: live_seat_view (poker.hpp; docs/design/unified_app.md §3.2, gui_contracts.md §4.15). The one place that
// maps an N-seat postflop node to the two seats that play it, so heads-up consumers (hand math, runout reports,
// Compare Nodes) need not learn N seats and the seat ids stay with the view.
#include <new>

#include "gpusolver/api/poker.hpp"

namespace gs::api {

namespace {

// Rows `live` of a seats x 1326 matrix (empty stays empty; a malformed size is left alone).
template <class V>
void rows(V& v, const I32Vec& live, size_t seats) {
  if (v.empty() || v.size() != seats * size_t(kNumCombos)) return;
  V out;
  out.reserve(2 * size_t(kNumCombos));
  for (int32_t s : live)
    out.insert(out.end(), v.begin() + std::ptrdiff_t(s) * kNumCombos, v.begin() + std::ptrdiff_t(s + 1) * kNumCombos);
  v = std::move(out);
}
// Entries `live` of a per-seat vector.
template <class V>
void entries(V& v, const I32Vec& live, size_t seats) {
  if (v.size() != seats) return;
  V out;
  for (int32_t s : live) out.push_back(v[size_t(s)]);
  v = std::move(out);
}
int32_t row_of(int32_t seat, const I32Vec& live) {
  return seat == live[0] ? 0 : seat == live[1] ? 1 : -1;
}

}  // namespace

NodeView live_seat_view(const NodeView& view) noexcept {
  try {
    const I32Vec& live = view.live_seats;
    const size_t n = view.seats.size();
    if (!view.status.ok() || live.size() != 2 || n < 2) return view;
    // MC14: two live seats inside a three-way pot (after a postflop fold) have no heads-up form: the folded
    // hand's cards are dead.
    if (view.flags.pot_players > 2) return view;
    if (live[0] < 0 || live[1] < 0 || size_t(live[0]) >= n || size_t(live[1]) >= n || live[0] == live[1])
      return view;
    // Already two-seat form: the heads-up engine ({0, 1} of 2) or a view this function made.
    if (n == 2 && view.seats[0].index == live[0] && view.seats[1].index == live[1]) return view;
    NodeView v = view;
    v.seats = {view.seats[size_t(live[0])], view.seats[size_t(live[1])]};
    rows(v.present, live, n);
    rows(v.reach, live, n);
    rows(v.ev, live, n);
    rows(v.ev_se, live, n);  // MC19: with ev (action_ev_se is per actor: unchanged)
    rows(v.equity, live, n);
    rows(v.eqr, live, n);
    rows(v.matchups, live, n);
    entries(v.seat_combos, live, n);
    entries(v.seat_ev, live, n);
    entries(v.seat_equity, live, n);
    entries(v.seat_eqr, live, n);
    entries(v.header.stacks, live, n);
    entries(v.header.committed, live, n);
    if (v.header.actor >= 0) v.header.actor = row_of(v.header.actor, live);
    for (Action& a : v.header.actions) a.seat = row_of(a.seat, live);
    return v;
  } catch (const std::bad_alloc&) {
    NodeView v;
    v.status = {Code::kOutOfMemory, "out of memory", ""};
    return v;
  } catch (...) {
    NodeView v;
    v.status = {Code::kInternal, "live_seat_view failed", ""};
    return v;
  }
}

}  // namespace gs::api
