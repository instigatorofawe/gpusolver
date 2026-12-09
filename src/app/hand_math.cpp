#include "app/hand_math.hpp"

#include <algorithm>
#include <limits>

namespace gs::app {

namespace {
int num_seats(const gs::api::NodeView& n) { return int(n.seats.size()); }
bool is_actor(const gs::api::NodeView& n, int seat) {
  const int na = int(n.header.actions.size());
  return n.header.actor == seat && na > 0 && int(n.strategy.size()) == na * kNumCombos;
}

// Value weights reach x matchups: the engine's matchup rows when it sends them (any seat count; MC7), else for
// HU nodes the opponent's reach with card removal; plain reach for other seat counts (the product over several
// opponents' ranges is the engine's to send, mc7.md backlog).
std::vector<double> value_weights(const gs::api::NodeView& n, int seat) {
  const float* reach = hand_row(n.reach, seat);
  std::vector<double> w(kNumCombos, 0);
  if (!reach) return w;
  const float* mrow = hand_row(n.matchups, seat);
  if (num_seats(n) != 2 && !mrow) {
    for (int c = 0; c < kNumCombos; ++c) w[size_t(c)] = reach[c];
    return w;
  }
  std::vector<double> m;
  if (mrow) {
    m.assign(mrow, mrow + kNumCombos);
  } else if (const float* opp = hand_row(n.reach, 1 - seat)) {
    m = matchups(opp, board_mask(n.header.board));
  } else {
    m.assign(kNumCombos, 1);
  }
  for (int c = 0; c < kNumCombos; ++c) w[size_t(c)] = double(reach[c]) * m[size_t(c)];
  return w;
}
}  // namespace

const float* hand_row(const gs::api::FloatVec& v, int row) {
  if (row < 0 || v.size() < size_t(row + 1) * kNumCombos) return nullptr;
  return v.data() + size_t(row) * kNumCombos;
}

bool present_at(const gs::api::NodeView& n, int seat, int combo) {
  const size_t i = size_t(seat) * kNumCombos + size_t(combo);
  return seat >= 0 && i < n.present.size() && n.present[i] != 0;
}

std::vector<double> matchups(const float* r, CardMask board) {
  const auto& cards = combo_table();
  double total = 0;
  double per_card[kNumCards] = {};
  for (int c = 0; c < kNumCombos; ++c) {
    const double v = r[c];
    if (v == 0) continue;
    total += v;
    per_card[cards[c].lo] += v;
    per_card[cards[c].hi] += v;
  }
  std::vector<double> out(kNumCombos, 0);
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & board) continue;
    out[size_t(c)] = std::max(0.0, total - per_card[cards[c].lo] - per_card[cards[c].hi] + double(r[c]));
  }
  return out;
}

std::vector<double> matchup_weights(const gs::api::NodeView& n, int seat) { return value_weights(n, seat); }

std::vector<double> action_weights(const gs::api::NodeView& n, int seat, const std::vector<int>& actions) {
  if (actions.empty() || !is_actor(n, seat)) return {};
  const int na = int(n.header.actions.size());
  std::vector<double> w(size_t(kNumCombos), 0);
  for (const int a : actions)
    if (a >= 0 && a < na)
      for (int c = 0; c < kNumCombos; ++c) w[size_t(c)] += n.strategy[size_t(a) * kNumCombos + size_t(c)];
  for (double& x : w) x = std::clamp(x, 0.0, 1.0);
  return w;
}

std::vector<ClassAggregate> class_grid(const gs::api::NodeView& n, int seat,
                                       const std::vector<float>* initial, const std::vector<uint8_t>* mask,
                                       bool real_freq) {
  const bool masked = mask && mask->size() == size_t(kNumCombos);
  const CardMask board = board_mask(n.header.board);
  const float* reach = hand_row(n.reach, seat);
  const bool actor = is_actor(n, seat);
  const int na = actor ? int(n.header.actions.size()) : 0;
  const float* ev_row = hand_row(n.ev, seat);
  const float* eq_row = hand_row(n.equity, seat);
  const float* eqr_row = hand_row(n.eqr, seat);
  const bool has_aev = actor && int(n.action_ev.size()) == na * kNumCombos;
  const float* se_row = ev_row ? hand_row(n.ev_se, seat) : nullptr;
  const bool has_ase = has_aev && n.action_ev_se.size() == n.action_ev.size();
  const std::vector<double> w =
      (ev_row || eq_row || eqr_row || has_aev || (real_freq && actor)) && reach ? value_weights(n, seat)
                                                                                 : std::vector<double>{};
  const double pot = double(n.header.pot);
  const bool use_initial = initial && initial->size() == size_t(kNumCombos);

  std::vector<ClassAggregate> out(kNumClasses);
  std::vector<double> aev_w(static_cast<size_t>(na), 0.0);
  std::vector<double> mix_real(static_cast<size_t>(na), 0.0);
  std::vector<double> ase(static_cast<size_t>(na), 0.0);
  // An action the class never plays: its combos' action values weighted by the value weights alone (review fix).
  std::vector<double> aev_u(static_cast<size_t>(na), 0.0), ase_u(static_cast<size_t>(na), 0.0);
  double u_w = 0;
  for (int k = 0; k < kNumClasses; ++k) {
    const HandClassInfo& info = class_table()[k];
    ClassAggregate& a = out[size_t(k)];
    a.cls = k;
    a.mix.assign(size_t(na), 0);
    a.action_ev.assign(has_aev ? size_t(na) : 0, 0);
    std::fill(aev_w.begin(), aev_w.end(), 0);
    std::fill(mix_real.begin(), mix_real.end(), 0);
    std::fill(ase.begin(), ase.end(), 0);
    std::fill(aev_u.begin(), aev_u.end(), 0);
    std::fill(ase_u.begin(), ase_u.end(), 0);
    u_w = 0;
    double init = 0, ev_sum = 0, eq_sum = 0, w_sum = 0, ev_reach = 0, eq_reach = 0, se_sum = 0, se_reach = 0;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[i];
      if (combo_mask(c) & board) continue;
      ++a.live_combos;
      if (use_initial) init += (*initial)[size_t(c)];
      if (!reach || !present_at(n, seat, c)) continue;
      const double r = reach[c];
      if (r <= 0) continue;
      if (masked && !(*mask)[size_t(c)]) {
        ++a.filtered_combos;
        continue;
      }
      ++a.present_combos;
      a.combos += r;
      const double wc = w.empty() ? r : w[size_t(c)];
      for (int x = 0; x < na; ++x) {
        const double p = n.strategy[size_t(x) * kNumCombos + size_t(c)];
        a.mix[size_t(x)] += r * p;
        if (real_freq) mix_real[size_t(x)] += wc * p;
        if (has_aev) {
          a.action_ev[size_t(x)] += wc * p * double(n.action_ev[size_t(x) * kNumCombos + size_t(c)]);
          aev_w[size_t(x)] += wc * p;
          if (has_ase && wc * p > 0)
            ase[size_t(x)] += wc * p * double(n.action_ev_se[size_t(x) * kNumCombos + size_t(c)]);
          aev_u[size_t(x)] += wc * double(n.action_ev[size_t(x) * kNumCombos + size_t(c)]);
          if (has_ase && wc > 0) ase_u[size_t(x)] += wc * double(n.action_ev_se[size_t(x) * kNumCombos + size_t(c)]);
        }
      }
      if (has_aev) u_w += wc;
      w_sum += wc;
      if (ev_row) ev_sum += wc * ev_row[c], ev_reach += r * ev_row[c];
      if (se_row) {
        if (wc > 0) se_sum += wc * se_row[c];
        se_reach += r * se_row[c];
      }
      if (eq_row) eq_sum += wc * eq_row[c], eq_reach += r * eq_row[c];
    }
    if (a.combos > 0) {
      if (real_freq && w_sum > 0) {
        for (int x = 0; x < na; ++x) a.mix[size_t(x)] = mix_real[size_t(x)] / w_sum;
      } else {
        for (double& m : a.mix) m /= a.combos;
      }
    } else {
      a.mix.clear();
      a.action_ev.clear();
    }
    // A played action: the EV of the combos that play it (weights x strategy). An action the class never plays:
    // the value weights alone, the class's EV if it took the action (the engine's estimate, not 0).
    if (has_ase && !a.action_ev.empty()) {
      a.action_ev_se.resize(a.action_ev.size());
      for (size_t x = 0; x < a.action_ev.size(); ++x)
        a.action_ev_se[x] = aev_w[x] > 0 ? ase[x] / aev_w[x]
                            : u_w > 0    ? ase_u[x] / u_w
                                         : std::numeric_limits<double>::infinity();
    }
    for (size_t x = 0; x < a.action_ev.size(); ++x)
      a.action_ev[x] = aev_w[x] > 0 ? a.action_ev[x] / aev_w[x] : u_w > 0 ? aev_u[x] / u_w : 0;
    // Reach weights when the matchup weights vanish (a hand blocking every opponent hand).
    const bool use_w = w_sum > 0;
    if (ev_row && a.combos > 0) a.ev = use_w ? ev_sum / w_sum : ev_reach / a.combos;
    if (se_row && a.combos > 0) a.ev_se = use_w ? se_sum / w_sum : se_reach / a.combos;
    if (eq_row && a.combos > 0) a.equity = use_w ? eq_sum / w_sum : eq_reach / a.combos;
    // E2b contract (gui_contracts.md §4.12): never synthesize EQR from stale EV / current equity.
    if ((eqr_row || !n.values_stale) && a.ev && a.equity)
      a.eqr = *a.equity > 0 && pot > 0 ? *a.ev / (*a.equity * pot) : 0;
    const double denom = use_initial ? init : double(a.live_combos);
    a.weight = denom > 0 ? std::min(1.0, a.combos / denom) : 0;
  }
  return out;
}

std::vector<std::optional<double>> class_compare_ev(const gs::api::NodeView& n, int seat, int action_a, int action_b,
                                                    const std::vector<uint8_t>* mask) {
  std::vector<std::optional<double>> out(kNumClasses, std::nullopt);
  const bool actor = is_actor(n, seat);
  const int na = actor ? int(n.header.actions.size()) : 0;
  if (!actor || action_a < 0 || action_a >= na || action_b < 0 || action_b >= na ||
      int(n.action_ev.size()) != na * kNumCombos)
    return out;
  const float* reach = hand_row(n.reach, seat);
  if (!reach) return out;
  const bool masked = mask && mask->size() == size_t(kNumCombos);
  const CardMask board = board_mask(n.header.board);
  const std::vector<double> w = value_weights(n, seat);
  const float* ev_a = n.action_ev.data() + size_t(action_a) * size_t(kNumCombos);
  const float* ev_b = n.action_ev.data() + size_t(action_b) * size_t(kNumCombos);
  for (int k = 0; k < kNumClasses; ++k) {
    const HandClassInfo& info = class_table()[k];
    double d_sum = 0, w_sum = 0, d_reach = 0, r_sum = 0;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[i];
      if (combo_mask(c) & board) continue;
      if (!present_at(n, seat, c)) continue;
      const double r = reach[c];
      if (r <= 0) continue;
      if (masked && !(*mask)[size_t(c)]) continue;
      const double diff = double(ev_a[c]) - double(ev_b[c]);
      const double wc = w[size_t(c)];
      d_sum += wc * diff;
      w_sum += wc;
      d_reach += r * diff;
      r_sum += r;
    }
    if (r_sum > 0) out[size_t(k)] = w_sum > 0 ? d_sum / w_sum : d_reach / r_sum;
  }
  return out;
}

RangeSummary range_summary(const gs::api::NodeView& n, int seat, const std::vector<uint8_t>* mask,
                           const std::vector<double>* weights) {
  if (weights && weights->size() != size_t(kNumCombos)) weights = nullptr;
  RangeSummary s;
  const float* reach = hand_row(n.reach, seat);
  if (!reach) return s;
  const bool actor = is_actor(n, seat);
  const int na = actor ? int(n.header.actions.size()) : 0;
  const float* ev_row = hand_row(n.ev, seat);
  const float* eq_row = hand_row(n.equity, seat);
  const float* eqr_row = hand_row(n.eqr, seat);
  const bool has_aev = actor && int(n.action_ev.size()) == na * kNumCombos;
  const bool has_matchups =
      num_seats(n) == 2 && (hand_row(n.matchups, seat) != nullptr || hand_row(n.reach, 1 - seat) != nullptr);
  const std::vector<double> w =
      (ev_row || eq_row || eqr_row || has_aev || (actor && has_matchups)) ? value_weights(n, seat)
                                                                          : std::vector<double>{};
  const float* se_row = ev_row ? hand_row(n.ev_se, seat) : nullptr;
  const bool has_ase = has_aev && n.action_ev_se.size() == n.action_ev.size();
  double w_sum = 0, ev = 0, eq = 0, se = 0;
  s.action_combos.assign(size_t(na), 0);
  std::vector<double> aev(size_t(na), 0), aw(size_t(na), 0), real_a(size_t(na), 0), ase(size_t(na), 0);
  for (int c = 0; c < kNumCombos; ++c) {
    if (!present_at(n, seat, c)) continue;
    if (mask && (mask->size() != size_t(kNumCombos) || !(*mask)[size_t(c)])) continue;
    const double k = weights ? (*weights)[size_t(c)] : 1.0;
    if (k <= 0) continue;
    const double r = reach[c] * k;
    s.combos += r;
    const double wc = (w.empty() ? double(reach[c]) : w[size_t(c)]) * k;
    w_sum += wc;
    if (ev_row) ev += wc * ev_row[c];
    if (se_row && wc > 0) se += wc * se_row[c];
    if (eq_row) eq += wc * eq_row[c];
    for (int x = 0; x < na; ++x) {
      const double p = n.strategy[size_t(x) * kNumCombos + size_t(c)];
      s.action_combos[size_t(x)] += r * p;
      if (has_matchups) real_a[size_t(x)] += wc * p;
      if (has_aev) {
        aev[size_t(x)] += wc * p * double(n.action_ev[size_t(x) * kNumCombos + size_t(c)]);
        aw[size_t(x)] += wc * p;
        if (has_ase && wc * p > 0)
          ase[size_t(x)] += wc * p * double(n.action_ev_se[size_t(x) * kNumCombos + size_t(c)]);
      }
    }
  }
  if (ev_row && w_sum > 0) s.ev = ev / w_sum;
  if (se_row && w_sum > 0) s.ev_se = se / w_sum;
  if (eq_row && w_sum > 0) s.equity = eq / w_sum;
  // E2b contract (gui_contracts.md §4.12): never synthesize EQR when values are stale and seat_eqr/eqr are empty.
  if ((eqr_row || !n.values_stale) && s.ev && s.equity)
    s.eqr = *s.equity > 0 && n.header.pot > 0 ? *s.ev / (*s.equity * double(n.header.pot)) : 0;
  s.action_freq.resize(size_t(na));
  for (int x = 0; x < na; ++x)
    s.action_freq[size_t(x)] = s.combos > 0 ? s.action_combos[size_t(x)] / s.combos : 0;
  if (has_matchups && na > 0) {
    s.action_freq_real.resize(size_t(na));
    for (int x = 0; x < na; ++x)
      s.action_freq_real[size_t(x)] = w_sum > 0 ? real_a[size_t(x)] / w_sum : 0;
  }
  if (has_aev) {
    s.action_ev.resize(size_t(na));
    for (int x = 0; x < na; ++x)
      s.action_ev[size_t(x)] = aw[size_t(x)] > 0 ? aev[size_t(x)] / aw[size_t(x)] : 0;
    if (has_ase) {
      s.action_ev_se.resize(size_t(na));
      for (int x = 0; x < na; ++x)
        s.action_ev_se[size_t(x)] =
            aw[size_t(x)] > 0 ? ase[size_t(x)] / aw[size_t(x)] : std::numeric_limits<double>::infinity();
    }
  }
  return s;
}

ClassDetail class_detail(const gs::api::NodeView& n, int seat, int cls, const std::vector<uint8_t>* mask) {
  if (mask && mask->size() != size_t(kNumCombos)) mask = nullptr;
  ClassDetail d;
  d.cls = cls;
  d.seat = seat;
  if (cls < 0 || cls >= kNumClasses) return d;
  const CardMask board = board_mask(n.header.board);
  const bool actor = is_actor(n, seat);
  const int na = actor ? int(n.header.actions.size()) : 0;
  const float* reach = hand_row(n.reach, seat);
  const float* ev_row = hand_row(n.ev, seat);
  const float* eq_row = hand_row(n.equity, seat);
  const float* eqr_row = hand_row(n.eqr, seat);
  const bool has_aev = actor && int(n.action_ev.size()) == na * kNumCombos;
  const float* se_row = ev_row ? hand_row(n.ev_se, seat) : nullptr;
  const bool has_ase = has_aev && n.action_ev_se.size() == n.action_ev.size();
  const double pot = double(n.header.pot);
  const HandClassInfo& info = class_table()[cls];
  for (int i = 0; i < info.count; ++i) {
    ComboRow row;
    row.combo = info.combos[i];
    const CardMask m = combo_mask(row.combo);
    if (m & board) {
      row.state = ComboRow::State::kBoardBlocked;
      const ComboCards cc = combo_table()[row.combo];
      row.blocker = (board >> cc.hi & 1) ? cc.hi : cc.lo;
      d.rows.push_back(std::move(row));
      continue;
    }
    const double r = reach ? reach[row.combo] : 0;
    if (!present_at(n, seat, row.combo) || r <= 0) {
      d.rows.push_back(std::move(row));
      continue;
    }
    if (mask && !(*mask)[size_t(row.combo)]) {
      row.filtered = true;
      d.rows.push_back(std::move(row));
      continue;
    }
    row.state = ComboRow::State::kPresent;
    row.reach = r;
    for (int x = 0; x < na; ++x) {
      row.strategy.push_back(n.strategy[size_t(x) * kNumCombos + size_t(row.combo)]);
      if (has_aev) row.action_ev.push_back(n.action_ev[size_t(x) * kNumCombos + size_t(row.combo)]);
      if (has_ase) row.action_ev_se.push_back(n.action_ev_se[size_t(x) * kNumCombos + size_t(row.combo)]);
    }
    if (ev_row) row.ev = ev_row[row.combo];
    if (se_row) row.ev_se = se_row[row.combo];
    if (eq_row) row.equity = eq_row[row.combo];
    if (eqr_row)
      row.eqr = eqr_row[row.combo];
    else if (!n.values_stale && row.ev && row.equity)
      row.eqr = *row.equity > 0 && pot > 0 ? *row.ev / (*row.equity * pot) : 0;
    d.rows.push_back(std::move(row));
  }
  d.aggregate = class_grid(n, seat, nullptr, mask)[size_t(cls)];
  return d;
}

}  // namespace gs::app
