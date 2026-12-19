#include "app/runouts_model.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <limits>
#include <numeric>
#include <sstream>

#include "app/card_nav.hpp"
#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"
#include "app/line_view.hpp"
#include "app/pk_cards.hpp"
#include "app/views.hpp"  // hand_noun

namespace gs::app {

using gs::api::ActionKind;
using gs::api::CardState;
using gs::api::Code;
using gs::api::NodeKind;
using gs::api::RunoutQuery;
using gs::api::RunoutReport;
using gs::api::RunoutRow;

namespace {

constexpr int kDeckSize = 52;
constexpr int kShortlistMax = 5;

std::string lower_copy(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string street_label(gs::api::Street st) {
  switch (st) {
    case gs::api::Street::kPreflop: return "Preflop";
    case gs::api::Street::kFlop: return "Flop";
    case gs::api::Street::kTurn: return "Turn";
    case gs::api::Street::kRiver: return "River";
  }
  return "Runout";
}

std::string signed_percent_delta(double delta) {
  if (!std::isfinite(delta)) return {};
  const double pct = delta * 100.0;
  if (std::fabs(pct) < 0.05) return "0.0%";
  return (pct > 0 ? "+" : "") + NumberFormat::fixed(pct, 1) + "%";
}

std::string combo_face(int combo_idx) {
  if (combo_idx < 0 || combo_idx >= gs::api::kNumCombos) return {};
  const auto& ci = combo_table()[size_t(combo_idx)];
  // High card first for display (e.g. A♠K♠).
  const int c0 = int(ci.hi), c1 = int(ci.lo);
  return card_face(c0) + card_face(c1);
}

std::optional<double> row_metric_value(const RunoutRow& r, const RunoutMetricChoice& m) {
  if (!r.available) return std::nullopt;
  switch (m.kind) {
    case RunoutMetricKind::kStrategy:
      return std::nullopt;
    case RunoutMetricKind::kActionFreq:
      if (m.index >= 0 && size_t(m.index) < r.action_freq.size() && std::isfinite(r.action_freq[size_t(m.index)]))
        return r.action_freq[size_t(m.index)];
      return std::nullopt;
    case RunoutMetricKind::kSeatEv:
      if (m.index >= 0 && size_t(m.index) < r.seat_ev.size() && std::isfinite(r.seat_ev[size_t(m.index)]))
        return r.seat_ev[size_t(m.index)];
      return std::nullopt;
    case RunoutMetricKind::kSeatEquity:
      if (m.index >= 0 && size_t(m.index) < r.seat_equity.size() && std::isfinite(r.seat_equity[size_t(m.index)]))
        return r.seat_equity[size_t(m.index)];
      return std::nullopt;
    case RunoutMetricKind::kSeatCombos:
      if (m.index >= 0 && size_t(m.index) < r.seat_combos.size() && std::isfinite(r.seat_combos[size_t(m.index)]))
        return r.seat_combos[size_t(m.index)];
      return std::nullopt;
  }
  return std::nullopt;
}

std::string format_metric_value(double v, const RunoutMetricChoice& m, const NumberFormat& fmt, double pot,
                                bool compact = false) {
  if (!std::isfinite(v)) return "–";
  switch (m.kind) {
    case RunoutMetricKind::kStrategy:
      return {};
    case RunoutMetricKind::kActionFreq:
    case RunoutMetricKind::kSeatEquity:
      return NumberFormat::percent(v, compact ? 0 : 1);
    case RunoutMetricKind::kSeatEv: {
      if (compact && fmt.units == Units::kChips) return NumberFormat::fixed(v, 1);
      return fmt.ev(v, pot);
    }
    case RunoutMetricKind::kSeatCombos:
      return NumberFormat::fixed(v, compact ? 0 : 1) + (compact ? "" : "c");
  }
  return "–";
}

std::vector<GridBand> strategy_bands_for(const gs::api::ActionVec& actions, const gs::api::DoubleVec& freqs,
                                         const std::vector<int>& perm, const std::vector<Rgb>& colors, int cell) {
  std::vector<GridBand> out;
  if (actions.empty() || freqs.empty()) return out;
  double sum = 0;
  for (const int a : perm)
    if (size_t(a) < freqs.size() && freqs[size_t(a)] > 0) sum += freqs[size_t(a)];
  if (!(sum > 0)) return out;
  double x = 0;
  for (const int a : perm) {
    if (size_t(a) >= freqs.size()) continue;
    const double f = std::max(0.0, freqs[size_t(a)]) / sum;
    if (f <= 1e-6) continue;
    GridBand b;
    b.cell = cell;
    b.x0 = float(x);
    x = std::min(1.0, x + f);
    b.x1 = float(x);
    b.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
    out.push_back(b);
  }
  if (!out.empty()) out.back().x1 = 1.0f;
  return out;
}

std::string row_detail_text(const RunoutReport& report, const RunoutRow& r, const NumberFormat& fmt, double pot,
                            const std::vector<int>& perm) {
  if (!r.available) return card_face(r.card) + ": dead (on board)";
  std::string out = r.card >= 0 ? card_face(r.card) : std::string("Average");
  if (r.card >= 0 && r.state == CardState::kIsomorphic && r.representative >= 0 && r.representative != r.card)
    out += " (~" + card_face(r.representative) + ")";
  if (r.card >= 0) out += "  ·  wt " + NumberFormat::percent(r.weight, 1);
  if (r.target_freq < 0.9999 && r.target_freq >= 0) out += "  ·  reach " + NumberFormat::percent(r.target_freq, 1);
  if (!report.actions.empty() && !r.action_freq.empty()) {
    std::string act;
    for (const int a : perm) {
      if (size_t(a) >= report.actions.size() || size_t(a) >= r.action_freq.size()) continue;
      act += (act.empty() ? "" : ", ") + action_label(report.actions[size_t(a)], fmt) + " " +
             NumberFormat::percent(r.action_freq[size_t(a)], 1);
    }
    if (!act.empty()) out += "  ·  " + act;
  }
  for (size_t s = 0; s < report.seats.size(); ++s) {
    std::string seat_part;
    if (s < r.seat_ev.size() && std::isfinite(r.seat_ev[s]))
      seat_part += "EV " + fmt.ev(r.seat_ev[s], pot);
    if (s < r.seat_equity.size() && std::isfinite(r.seat_equity[s]))
      seat_part += (seat_part.empty() ? "" : ", ") + std::string("Eq ") + NumberFormat::percent(r.seat_equity[s], 1);
    if (s < r.seat_combos.size() && std::isfinite(r.seat_combos[s]))
      seat_part += (seat_part.empty() ? "" : ", ") + NumberFormat::fixed(r.seat_combos[s], 1) + "c";
    if (!seat_part.empty()) out += "  ·  " + seat_name(report.seats, int(s)) + ": " + seat_part;
  }
  return out;
}

RunoutRow weighted_subset_average(const RunoutReport& report, const std::vector<const RunoutRow*>& subset) {
  RunoutRow avg;
  avg.card = -1;
  avg.available = !subset.empty();
  avg.state = CardState::kDealt;
  avg.representative = -1;
  avg.path = report.template_path;
  double w_card = 0;
  double w_target = 0;
  for (const RunoutRow* r : subset) {
    if (!r || !r->available) continue;
    w_card += r->weight;
    w_target += r->weight * r->target_freq;
  }
  avg.weight = w_card;
  avg.target_freq = w_card > 0 ? w_target / w_card : 0;
  for (const RunoutRow* r : subset) {
    if (!r || !r->available) continue;
    if (w_card > 0) {
      if (avg.seat_combos.empty() && !r->seat_combos.empty()) avg.seat_combos.assign(r->seat_combos.size(), 0.0);
      for (size_t i = 0; i < r->seat_combos.size() && i < avg.seat_combos.size(); ++i)
        avg.seat_combos[i] += (r->weight / w_card) * r->seat_combos[i];
    }
    const double wt = r->weight * r->target_freq;
    if (w_target > 0 && wt > 0) {
      const double f = wt / w_target;
      auto accum = [&](gs::api::DoubleVec& dst, const gs::api::DoubleVec& src) {
        if (src.empty()) return;
        if (dst.empty()) dst.assign(src.size(), 0.0);
        for (size_t i = 0; i < src.size() && i < dst.size(); ++i) dst[i] += f * src[i];
      };
      accum(avg.action_freq, r->action_freq);
      accum(avg.seat_ev, r->seat_ev);
      accum(avg.seat_equity, r->seat_equity);
      accum(avg.action_ev_avg, r->action_ev_avg);
    }
  }
  return avg;
}

HeatScale build_scale(const RunoutReport& report, const RunoutMetricChoice& metric, const ActionPalette& pal,
                      double center_hint) {
  std::vector<double> vals;
  vals.reserve(report.rows.size());
  for (const auto& r : report.rows) {
    if (auto v = row_metric_value(r, metric)) vals.push_back(*v);
  }
  if (metric.kind == RunoutMetricKind::kSeatCombos) {
    const auto hp = pal.heat == HeatScale::Palette::kRedGreen ? HeatScale::Palette::kYellowRange
                                                              : HeatScale::Palette::kStandard;
    return HeatScale::fitting(vals, HeatScale::Kind::kSequential, 0, hp);
  }
  double centre = center_hint;
  if (!std::isfinite(centre)) {
    if (!vals.empty()) {
      double s = 0;
      for (double v : vals) s += v;
      centre = s / double(vals.size());
    } else {
      centre = 0.5;
    }
  }
  return HeatScale::fitting(vals, HeatScale::Kind::kDiverging, centre, pal.heat);
}

// PL7e: "12 hands" / "focus: loading…" for a card's focus answer.
std::string focus_count_text(const RunoutFocusCard& c, bool omaha) {
  if (!c.done) return "Focus: loading…";
  if (!c.status.ok()) return "Focus: " + c.status.message;
  return std::to_string(c.hands) + " " + hand_noun(omaha, c.hands != 1, false);
}

std::string tsv_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '\t' || c == '\n' || c == '\r')
      out += ' ';
    else
      out += c;
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Template resolution & line_freq formatting
// ---------------------------------------------------------------------------------------------------------

std::optional<RunoutTemplate> runout_template_for(std::string_view path, NodeKind kind) {
  std::vector<std::string> steps = path_steps(path);
  if (kind == NodeKind::kChance) {
    RunoutTemplate t;
    t.chance_path = steps.empty() ? "-" : join_steps(steps, steps.size());
    t.deal_step = steps.size();
    steps.push_back("D*");
    t.template_path = join_steps(steps, steps.size());
    t.current_card = -1;
    return t;
  }
  const auto deals = deal_steps(path);
  if (deals.empty()) return std::nullopt;
  const auto& last = deals.back();
  // UA1: the flop of a preflop-rooted tree is a 3-card deal; runout reports serve one-card deals only.
  if (last.flop()) return std::nullopt;
  RunoutTemplate t;
  t.deal_step = last.step;
  t.current_card = last.card;
  t.chance_path = last.step == 0 ? "-" : join_steps(steps, last.step);
  steps[last.step] = "D*";
  t.template_path = join_steps(steps, steps.size());
  return t;
}

std::string format_line_freq(double f) {
  if (!std::isfinite(f) || f < 0.0) return {};
  if (f <= 0.0) return "0%";
  if (f >= 0.9995) return "100%";
  if (f >= 0.01) return NumberFormat::fixed(f * 100.0, 1) + "%";
  if (f >= 0.0001) return NumberFormat::fixed(f * 100.0, 2) + "%";
  return "<0.01%";
}

// ---------------------------------------------------------------------------------------------------------
// Browser top-right boxes
// ---------------------------------------------------------------------------------------------------------

FreqBoxModel combo_vs_frequencies(const gs::api::NodeView& node_in, int hand_class, int combo_index,
                                  const NumberFormat& fmt, const ActionPalette& pal, BandOrder order) {
  // UA1 (unified_app.md §3.2): the opponents are the live seats only; at a postflop node of an N-seat solution the
  // folded seats' rows would count as opponents, so the two-seat view is used.
  gs::api::NodeView mapped;
  if (has_live_pair(node_in)) mapped = two_seat_view(node_in);
  const gs::api::NodeView& node = has_live_pair(node_in) ? mapped : node_in;
  FreqBoxModel m;
  const auto& h = node.header;
  if (h.kind != NodeKind::kDecision || h.actions.empty() || h.actor < 0 || size_t(h.actor) >= node.seats.size()) {
    m.note = "No decision at this node";
    return m;
  }
  if (combo_index < 0 && hand_class < 0) {
    m.note = "Hover a hand in the grid";
    return m;
  }
  const int n_act = int(h.actions.size());
  const int actor = h.actor;
  const size_t actor_off = size_t(actor) * size_t(gs::api::kNumCombos);
  if (node.reach.size() < actor_off + gs::api::kNumCombos || node.present.size() < actor_off + gs::api::kNumCombos ||
      node.strategy.size() < size_t(n_act) * size_t(gs::api::kNumCombos)) {
    m.note = "No strategy data";
    return m;
  }

  const CardMask bm = board_mask(h.board);
  std::vector<std::pair<int, double>> opp_combos;
  if (combo_index >= 0 && combo_index < gs::api::kNumCombos) {
    m.subtitle = "vs " + combo_face(combo_index);
    if ((combo_mask(combo_index) & bm) != 0) {
      m.note = "Blocked by board";
      return m;
    }
    opp_combos.emplace_back(combo_index, 1.0);
  } else if (hand_class >= 0 && hand_class < gs::api::kNumClasses) {
    const auto& hc = class_table()[size_t(hand_class)];
    m.subtitle = "vs " + hc.name;
    double opp_w_sum = 0;
    std::vector<int> live;
    for (int k = 0; k < hc.count; ++k) {
      const int ci = int(hc.combos[size_t(k)]);
      if ((combo_mask(ci) & bm) != 0) continue;
      live.push_back(ci);
      double w = 0;
      for (size_t s = 0; s < node.seats.size(); ++s) {
        if (int(s) == actor) continue;
        const size_t idx = s * size_t(gs::api::kNumCombos) + size_t(ci);
        if (idx < node.present.size() && node.present[idx] && idx < node.reach.size()) w += double(node.reach[idx]);
      }
      opp_w_sum += w;
      opp_combos.emplace_back(ci, w);
    }
    if (live.empty()) {
      m.note = "Blocked by board";
      return m;
    }
    if (!(opp_w_sum > 0)) {
      for (auto& [ci, w] : opp_combos) w = 1.0;
    }
  } else {
    m.note = "Hover a hand in the grid";
    return m;
  }

  // Compute acting seat's whole-range baseline frequencies and card-removal-adjusted frequencies.
  std::vector<double> base_mass(size_t(n_act), 0.0);
  double base_total = 0.0;
  std::vector<double> cond_mass(size_t(n_act), 0.0);
  double cond_total = 0.0;

  for (int c = 0; c < gs::api::kNumCombos; ++c) {
    if (!node.present[actor_off + size_t(c)]) continue;
    const double r = double(node.reach[actor_off + size_t(c)]);
    if (!(r > 0)) continue;
    base_total += r;
    for (int a = 0; a < n_act; ++a)
      base_mass[size_t(a)] += r * double(node.strategy[size_t(a) * size_t(gs::api::kNumCombos) + size_t(c)]);
  }

  for (const auto& [opp_c, opp_w] : opp_combos) {
    if (!(opp_w > 0)) continue;
    const CardMask om = combo_mask(opp_c);
    for (int c = 0; c < gs::api::kNumCombos; ++c) {
      if (!node.present[actor_off + size_t(c)]) continue;
      if ((combo_mask(c) & om) != 0) continue;
      const double r = double(node.reach[actor_off + size_t(c)]);
      if (!(r > 0)) continue;
      const double wr = opp_w * r;
      cond_total += wr;
      for (int a = 0; a < n_act; ++a)
        cond_mass[size_t(a)] += wr * double(node.strategy[size_t(a) * size_t(gs::api::kNumCombos) + size_t(c)]);
    }
  }

  if (!(cond_total > 0)) {
    m.note = "No unblocked actor combos";
    return m;
  }

  const auto perm = band_permutation(h.actions, order);
  const auto colors = pal.colors(h.actions);
  gs::api::DoubleVec cond_freqs(size_t(n_act), 0.0);
  for (int a = 0; a < n_act; ++a) cond_freqs[size_t(a)] = cond_mass[size_t(a)] / cond_total;

  for (const int a : perm) {
    const double f = cond_freqs[size_t(a)];
    const double base_f = size_t(a) < node.action_freq.size()
                              ? node.action_freq[size_t(a)]
                              : (base_total > 0 ? base_mass[size_t(a)] / base_total : f);
    FreqBoxRow row;
    row.label = sized_action_label(h.actions[size_t(a)], fmt);
    row.short_label = action_label(h.actions[size_t(a)], fmt);
    row.freq = f;
    row.delta = f - base_f;
    row.freq_text = NumberFormat::percent(f, 1);
    row.delta_text = signed_percent_delta(row.delta);
    row.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
    row.tip = row.label + " " + m.subtitle + ": " + row.freq_text + " (range " + NumberFormat::percent(base_f, 1) +
              ", " + row.delta_text + ")";
    m.rows.push_back(std::move(row));
  }
  m.mix = strategy_bands_for(h.actions, cond_freqs, perm, colors, 0);
  m.has_data = !m.rows.empty();
  return m;
}

FreqBoxModel runout_avg_frequencies(const RunoutReport& report, const NumberFormat& fmt, const ActionPalette& pal,
                                    BandOrder order) {
  FreqBoxModel m;
  if (!report.status.ok()) {
    m.note = report.status.message.empty() ? "No runout data" : report.status.message;
    return m;
  }
  int avail = 0;
  for (const auto& r : report.rows) avail += r.available ? 1 : 0;
  m.subtitle = street_label(report.street) + " avg (" + std::to_string(avail) + ")";
  if (report.target_kind != NodeKind::kDecision || report.actions.empty() || report.average.action_freq.empty()) {
    m.note = report.target_kind == NodeKind::kTerminalShowdown ? "Showdown across runouts"
           : report.target_kind == NodeKind::kTerminalFold   ? "Fold across runouts"
                                                             : "No decision at target";
    return m;
  }
  const auto perm = band_permutation(report.actions, order);
  const auto colors = pal.colors(report.actions);
  for (const int a : perm) {
    if (size_t(a) >= report.average.action_freq.size()) continue;
    const double f = report.average.action_freq[size_t(a)];
    FreqBoxRow row;
    row.label = sized_action_label(report.actions[size_t(a)], fmt);
    row.short_label = action_label(report.actions[size_t(a)], fmt);
    row.freq = f;
    row.freq_text = NumberFormat::percent(f, 1);
    row.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
    row.tip = row.label + " across " + std::to_string(avail) + " " + lower_copy(street_label(report.street)) +
              " cards: " + row.freq_text;
    m.rows.push_back(std::move(row));
  }
  m.mix = strategy_bands_for(report.actions, report.average.action_freq, perm, colors, 0);
  m.has_data = !m.rows.empty();
  return m;
}

// ---------------------------------------------------------------------------------------------------------
// Runout metrics & filters
// ---------------------------------------------------------------------------------------------------------

namespace {
// The seat metrics of report rows `seats` (row r: "eq:r", "ev:r", "combos:r").
void append_seat_choices(std::vector<RunoutMetricChoice>& out, const gs::api::SeatVec& seats) {
  for (size_t s = 0; s < seats.size(); ++s) {
    const std::string sn = seat_name(seats, int(s));
    out.push_back({"eq:" + std::to_string(s), "Eq " + sn, "Eq " + sn, RunoutMetricKind::kSeatEquity, int(s), false,
                   true});
    out.push_back({"ev:" + std::to_string(s), "EV " + sn, "EV " + sn, RunoutMetricKind::kSeatEv, int(s), true, false});
    out.push_back({"combos:" + std::to_string(s), "Range " + sn, "Rng " + sn, RunoutMetricKind::kSeatCombos, int(s),
                   false, false});
  }
}
}  // namespace

std::vector<RunoutMetricChoice> runout_metric_choices(const RunoutReport& report, const NumberFormat& fmt,
                                                      BandOrder order) {
  std::vector<RunoutMetricChoice> out;
  if (report.target_kind == NodeKind::kDecision && !report.actions.empty()) {
    out.push_back({"strategy", "Strategy", "Strategy", RunoutMetricKind::kStrategy, -1, false, false});
    const auto perm = band_permutation(report.actions, order);
    const std::string actor_lbl = seat_name(report.seats, report.actor);
    for (const int a : perm) {
      const std::string lbl = action_label(report.actions[size_t(a)], fmt);
      out.push_back({"action:" + std::to_string(a), actor_lbl + " " + lbl, lbl, RunoutMetricKind::kActionFreq, a,
                     false, false});
    }
  }
  append_seat_choices(out, report.seats);
  return out;
}

std::vector<RunoutMetricChoice> runout_seat_choices(const gs::api::NodeView& node) {
  gs::api::SeatVec seats;  // the report's rows: panel_seats gives the live pair [OOP, IP] where reports map it
  for (const int s : panel_seats(node))
    if (s >= 0 && size_t(s) < node.seats.size()) seats.push_back(node.seats[size_t(s)]);
  std::vector<RunoutMetricChoice> out;
  append_seat_choices(out, seats);
  return out;
}

uint8_t runout_card_tags(std::span<const int32_t> board, int card) {
  if (card < 0 || card >= kDeckSize) return 0;
  uint8_t tags = 0;
  const int r = card_rank(card);
  const int s = card_suit(card);
  int max_rank = -1;
  int suit_count = 0;
  bool pairs = false;
  for (const int32_t bc : board) {
    if (bc < 0 || bc >= kDeckSize) continue;
    const int br = card_rank(bc);
    if (br > max_rank) max_rank = br;
    if (br == r) pairs = true;
    if (card_suit(bc) == s) ++suit_count;
  }
  if (pairs) tags |= kTagPairsBoard;
  if (suit_count >= 2) tags |= kTagFlushCard;
  if (max_rank >= 0 && r > max_rank) tags |= kTagOvercard;
  if (r >= 8) tags |= kTagBroadway;  // T(8), J(9), Q(10), K(11), A(12)
  if (r <= 4) tags |= kTagLow;       // 2(0)..6(4)
  return tags;
}

bool matches_runout_filter(std::span<const int32_t> board, int card, const RunoutFilter& filter) {
  if (card < 0 || card >= kDeckSize) return false;
  const uint8_t tags = runout_card_tags(board, card);
  if ((tags & filter.required_tags) != filter.required_tags) return false;
  if (filter.text.empty()) return true;

  // Tokenize whitespace/comma separated OR clauses (e.g. "A K", "h", "8d", "pair", "flush", "over").
  std::vector<std::string> tokens;
  std::string cur;
  for (const char ch : filter.text) {
    if (ch == ' ' || ch == ',' || ch == ';' || ch == '|') {
      if (!cur.empty()) tokens.push_back(cur), cur.clear();
    } else {
      cur.push_back(ch);
    }
  }
  if (!cur.empty()) tokens.push_back(cur);
  if (tokens.empty()) return true;

  const int r = card_rank(card);
  const int s = card_suit(card);
  static constexpr char kRanks[] = "23456789TJQKA";
  static constexpr char kSuits[] = "cdhs";
  const char rank_ch = kRanks[r];
  const char suit_ch = kSuits[s];

  for (const std::string& raw : tokens) {
    const std::string tok = lower_copy(raw);
    if (tok == "pair" || tok == "paired" || tok == "pairs") {
      if (tags & kTagPairsBoard) return true;
      continue;
    }
    if (tok == "flush" || tok == "fd") {
      if (tags & kTagFlushCard) return true;
      continue;
    }
    if (tok == "over" || tok == "overcard" || tok == "overcards") {
      if (tags & kTagOvercard) return true;
      continue;
    }
    if (tok == "broadway" || tok == "broadways" || tok == "high") {
      if (tags & kTagBroadway) return true;
      continue;
    }
    if (tok == "low") {
      if (tags & kTagLow) return true;
      continue;
    }
    if (const auto parsed = parse_card(raw)) {
      if (*parsed == card) return true;
      continue;
    }
    // Single suit character (c/d/h/s or unicode suit symbol)
    if (tok == "c" || raw == "♣" || tok == "clubs" || tok == "club") {
      if (suit_ch == 'c') return true;
      continue;
    }
    if (tok == "d" || raw == "♦" || tok == "diamonds" || tok == "diamond") {
      if (suit_ch == 'd') return true;
      continue;
    }
    if (tok == "h" || raw == "♥" || tok == "hearts" || tok == "heart") {
      if (suit_ch == 'h') return true;
      continue;
    }
    if (tok == "s" || raw == "♠" || tok == "spades" || tok == "spade") {
      if (suit_ch == 's') return true;
      continue;
    }
    // Single rank character ("A", "K", "T", "8", "10")
    if (raw == "10") {
      if (rank_ch == 'T') return true;
      continue;
    }
    if (raw.size() == 1) {
      const char up = char(std::toupper(static_cast<unsigned char>(raw[0])));
      if (up == rank_ch) return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------------------------------------
// Runout 13 x 4 Grid (ranks 2..A columns 0..12, suits ♣ ♦ ♥ ♠ rows 0..3)
// ---------------------------------------------------------------------------------------------------------

RunoutGridModel build_runout_grid(const RunoutReport& report, const RunoutGridOptions& opts) {
  RunoutGridModel g;
  g.is_strategy = opts.metric.kind == RunoutMetricKind::kStrategy && !report.actions.empty();
  const auto perm = band_permutation(report.actions, opts.band_order);
  const auto act_colors = opts.palette.colors(report.actions);
  const auto suit_cols = deck_suit_colors(opts.four_colour_deck);

  const std::optional<double> avg_val = row_metric_value(report.average, opts.metric);
  const HeatScale scale = build_scale(report, opts.metric, opts.palette, avg_val.value_or(NAN));

  g.cells.resize(size_t(kDeckSize));
  std::array<std::vector<const RunoutRow*>, 4> by_suit;
  std::vector<const RunoutRow*> matched_rows;
  std::vector<RunoutShortlistItem> scored;
  bool any_scalar_value = false;

  const Rgb empty_bg = not_in_range_color(opts.theme);
  const Rgb empty_ink = empty_bg.legible_text();

  for (int c = 0; c < kDeckSize; ++c) {
    RunoutCell& cell = g.cells[size_t(c)];
    cell.card = c;
    cell.col = card_rank(c);  // 0 = 2 .. 12 = A (standard 2..A x ♣..♠ runout orientation)
    cell.row = card_suit(c);  // 0 = ♣ .. 3 = ♠
    cell.label = card_face(c);
    cell.suit_color = suit_cols[size_t(cell.row)];
    cell.current = (c == opts.current_card);

    if (size_t(c) >= report.rows.size() || !report.rows[size_t(c)].available) {
      cell.available = false;
      cell.matched = false;
      cell.detail = cell.label + ": dead (on board)";
      continue;
    }

    const RunoutRow& r = report.rows[size_t(c)];
    cell.available = true;
    cell.isomorphic = (r.state == CardState::kIsomorphic && r.representative >= 0 && r.representative != c);
    cell.path = r.path;
    cell.matched = matches_runout_filter(opts.board, c, opts.filter);
    cell.detail = row_detail_text(report, r, opts.format, opts.pot, perm);
    if (opts.focus && size_t(c) < opts.focus->size())  // PL7e: the group's hands at this card
      cell.detail += "  ·  " + focus_count_text((*opts.focus)[size_t(c)], opts.focus_omaha);
    ++g.available_count;
    if (cell.matched) {
      ++g.matched_count;
      matched_rows.push_back(&r);
      by_suit[size_t(cell.row)].push_back(&r);
    }

    if (g.is_strategy) {
      cell.bands = strategy_bands_for(report.actions, r.action_freq, perm, act_colors, c);
      cell.background = !cell.bands.empty() ? cell.bands.front().color : empty_bg;
      cell.text_color = cell.background.legible_text();
    } else if (const auto v = row_metric_value(r, opts.metric)) {
      any_scalar_value = true;
      cell.has_value = true;
      cell.value = *v;
      cell.value_text = format_metric_value(*v, opts.metric, opts.format, opts.pot, false);
      cell.background = scale.color(*v);
      cell.text_color = cell.background.legible_text();
      if (cell.matched) {
        scored.push_back({c, cell.label, cell.value_text, cell.path, *v, cell.background, cell.text_color});
      }
    } else {
      cell.value_text = "–";
      cell.background = empty_bg;
      cell.text_color = empty_ink;
    }
  }

  auto fill_avg_cell = [&](RunoutCell& dst, const RunoutRow& r, std::string lbl, int row_idx) {
    dst.card = -1;
    dst.col = 13;
    dst.row = row_idx;
    dst.label = std::move(lbl);
    dst.available = r.available;
    dst.matched = r.available;
    dst.suit_color = row_idx >= 0 && row_idx < 4 ? suit_cols[size_t(row_idx)] : Rgb{};
    dst.detail = r.available ? row_detail_text(report, r, opts.format, opts.pot, perm) : "No matching cards";
    if (!r.available) {
      dst.value_text = "–";
      dst.background = empty_bg;
      dst.text_color = empty_ink;
      return;
    }
    if (g.is_strategy) {
      dst.bands = strategy_bands_for(report.actions, r.action_freq, perm, act_colors, -1);
      dst.background = !dst.bands.empty() ? dst.bands.front().color : empty_bg;
      dst.text_color = dst.background.legible_text();
    } else if (const auto v = row_metric_value(r, opts.metric)) {
      dst.has_value = true;
      dst.value = *v;
      dst.value_text = format_metric_value(*v, opts.metric, opts.format, opts.pot, false);
      dst.background = scale.color(*v);
      dst.text_color = dst.background.legible_text();
    } else {
      dst.value_text = "–";
      dst.background = empty_bg;
      dst.text_color = empty_ink;
    }
  };

  for (int s = 0; s < 4; ++s) {
    const RunoutRow suit_avg = weighted_subset_average(report, by_suit[size_t(s)]);
    fill_avg_cell(g.suit_averages[size_t(s)], suit_avg, suit_symbol(s), s);
  }
  fill_avg_cell(g.average, report.average, "Avg", -1);
  if (opts.filter.active()) {
    const RunoutRow filt_avg = weighted_subset_average(report, matched_rows);
    fill_avg_cell(g.filtered_average, filt_avg, "Filt", -1);
  } else {
    g.filtered_average = g.average;
  }

  // Heat legend (for scalar metrics with at least one valid value on the grid, even if a filter matches 0 cards).
  if (!g.is_strategy && any_scalar_value) {
    g.show_legend = true;
    const ViewMode legend_mode = opts.metric.kind == RunoutMetricKind::kSeatEv      ? ViewMode::kEv
                               : opts.metric.kind == RunoutMetricKind::kSeatCombos ? ViewMode::kRange
                                                                                   : ViewMode::kEquity;
    g.legend = heat_legend(scale, legend_mode, opts.format, opts.pot);
    // Override labels so they match our exact metric formatting.
    g.legend.low = format_metric_value(scale.lower, opts.metric, opts.format, opts.pot, false);
    g.legend.mid = format_metric_value(scale.centre, opts.metric, opts.format, opts.pot, false);
    g.legend.high = format_metric_value(scale.upper, opts.metric, opts.format, opts.pot, false);
  }

  // Shortlist: top 5 highest and bottom 5 lowest matching cards.
  if (!scored.empty()) {
    std::stable_sort(scored.begin(), scored.end(),
                     [](const RunoutShortlistItem& a, const RunoutShortlistItem& b) {
                       return a.value != b.value ? a.value > b.value : a.card > b.card;
                     });
    const size_t n_hi = std::min<size_t>(size_t(kShortlistMax), scored.size());
    g.highest.assign(scored.begin(), scored.begin() + std::ptrdiff_t(n_hi));
    const size_t n_lo = std::min<size_t>(size_t(kShortlistMax), scored.size());
    for (size_t i = 0; i < n_lo; ++i) g.lowest.push_back(scored[scored.size() - 1 - i]);
  }

  // Summary line.
  if (opts.filter.active()) {
    g.summary_line = std::to_string(g.matched_count) + " / " + std::to_string(g.available_count) + " cards";
    if (g.filtered_average.has_value) g.summary_line += " · Filtered avg: " + g.filtered_average.value_text;
    if (g.average.has_value) g.summary_line += " (All: " + g.average.value_text + ")";
  } else {
    g.summary_line = std::to_string(g.available_count) + " cards";
    if (g.average.has_value) g.summary_line += " · Avg: " + g.average.value_text;
  }
  return g;
}

// ---------------------------------------------------------------------------------------------------------
// Sortable Report Table (Tab 1 of RunoutsWindow)
// ---------------------------------------------------------------------------------------------------------

RunoutTableModel build_runout_table(const RunoutReport& report, const RunoutGridOptions& opts, int sort_column,
                                    bool descending) {
  RunoutTableModel t;
  const auto perm = band_permutation(report.actions, opts.band_order);
  const auto suit_cols = deck_suit_colors(opts.four_colour_deck);

  bool show_reach = false;
  for (const auto& r : report.rows)
    if (r.available && r.target_freq < 0.9999) {
      show_reach = true;
      break;
    }

  // Columns: Card | [Hands (focus)] | Weight | [Reach] | <actions...> | per-seat EV / Eq / Combos
  t.columns.push_back({"Card", "Runout card"});
  if (opts.focus) t.columns.push_back({hand_noun(opts.focus_omaha, true, true), runout_focus_tip(opts.focus_omaha)});
  t.columns.push_back({"Weight", "Deal probability given both ranges"});
  if (show_reach) t.columns.push_back({"Reach", "Probability of reaching the target after the deal"});
  for (const int a : perm) {
    const std::string lbl = action_label(report.actions[size_t(a)], opts.format);
    t.columns.push_back({lbl, "Action frequency: " + sized_action_label(report.actions[size_t(a)], opts.format)});
  }
  const bool has_ev = !report.average.seat_ev.empty();
  const bool has_eq = !report.average.seat_equity.empty();
  const bool has_combos = !report.average.seat_combos.empty();
  for (size_t s = 0; s < report.seats.size(); ++s) {
    const std::string sn = seat_name(report.seats, int(s));
    if (has_ev) t.columns.push_back({"EV " + sn, sn + " range EV"});
    if (has_eq) t.columns.push_back({"Eq " + sn, sn + " range equity"});
    if (has_combos) t.columns.push_back({"Rng " + sn, sn + " weighted combos"});
  }

  auto make_row = [&](const RunoutRow& r, bool is_avg) {
    RunoutTableRow row;
    row.card = r.card;
    row.is_average = is_avg;
    row.isomorphic = !is_avg && r.state == CardState::kIsomorphic && r.representative >= 0 && r.representative != r.card;
    row.current = !is_avg && r.card == opts.current_card;
    row.label = is_avg ? "Average" : card_face(r.card) + (row.isomorphic ? "~" : "");
    row.path = is_avg ? std::string() : r.path;
    row.suit_color = !is_avg && r.card >= 0 ? suit_cols[size_t(card_suit(r.card))] : Rgb{};

    row.sort_keys.push_back(is_avg ? 1e9 : double(r.card));  // col 0: Card
    if (opts.focus) {  // PL7e: the group's hands at this card
      const RunoutFocusCard* fc =
          !is_avg && r.card >= 0 && size_t(r.card) < opts.focus->size() ? &(*opts.focus)[size_t(r.card)] : nullptr;
      const bool known = fc && fc->done && fc->status.ok();
      row.values.push_back(is_avg ? std::string() : known ? std::to_string(fc->hands) : fc && fc->done ? "–" : "…");
      row.sort_keys.push_back(known ? double(fc->hands) : -1.0);
    }
    // Weight
    row.values.push_back((is_avg && r.weight >= 0.9999) ? "100%" : NumberFormat::percent(r.weight, 2));
    row.sort_keys.push_back(r.weight);
    // Reach
    if (show_reach) {
      row.values.push_back(NumberFormat::percent(r.target_freq, 1));
      row.sort_keys.push_back(r.target_freq);
    }
    // Actions
    for (const int a : perm) {
      const bool ok = size_t(a) < r.action_freq.size() && std::isfinite(r.action_freq[size_t(a)]);
      row.values.push_back(ok ? NumberFormat::percent(r.action_freq[size_t(a)], 1) : "–");
      row.sort_keys.push_back(ok ? r.action_freq[size_t(a)] : -1e9);
    }
    // Per-seat EV / Eq / Combos
    for (size_t s = 0; s < report.seats.size(); ++s) {
      if (has_ev) {
        const bool ok = s < r.seat_ev.size() && std::isfinite(r.seat_ev[s]);
        row.values.push_back(ok ? opts.format.ev(r.seat_ev[s], opts.pot) : "–");
        row.sort_keys.push_back(ok ? r.seat_ev[s] : -1e9);
      }
      if (has_eq) {
        const bool ok = s < r.seat_equity.size() && std::isfinite(r.seat_equity[s]);
        row.values.push_back(ok ? NumberFormat::percent(r.seat_equity[s], 1) : "–");
        row.sort_keys.push_back(ok ? r.seat_equity[s] : -1e9);
      }
      if (has_combos) {
        const bool ok = s < r.seat_combos.size() && std::isfinite(r.seat_combos[s]);
        row.values.push_back(ok ? NumberFormat::fixed(r.seat_combos[s], 1) : "–");
        row.sort_keys.push_back(ok ? r.seat_combos[s] : -1e9);
      }
    }
    return row;
  };

  // Row 0: pinned Average (or Filtered Average when a filter is active, with All Average if unfiltered).
  std::vector<const RunoutRow*> matched;
  std::vector<RunoutTableRow> card_rows;
  for (const auto& r : report.rows) {
    if (!r.available) continue;
    if (!matches_runout_filter(opts.board, r.card, opts.filter)) continue;
    matched.push_back(&r);
    card_rows.push_back(make_row(r, false));
  }

  const int clamped_col = (sort_column >= 0 && size_t(sort_column) < t.columns.size()) ? sort_column : 0;
  t.sort_column = clamped_col;
  t.sort_descending = descending;
  std::stable_sort(card_rows.begin(), card_rows.end(), [&](const RunoutTableRow& a, const RunoutTableRow& b) {
    const double ka = size_t(clamped_col) < a.sort_keys.size() ? a.sort_keys[size_t(clamped_col)] : 0.0;
    const double kb = size_t(clamped_col) < b.sort_keys.size() ? b.sort_keys[size_t(clamped_col)] : 0.0;
    if (ka != kb) return descending ? ka > kb : ka < kb;
    return a.card > b.card;
  });

  // Always pin Average at row 0!
  if (opts.filter.active() && !matched.empty()) {
    RunoutTableRow filt = make_row(weighted_subset_average(report, matched), true);
    filt.label = "Filtered avg (" + std::to_string(matched.size()) + ")";
    t.rows.push_back(std::move(filt));
  } else if (report.average.available) {
    t.rows.push_back(make_row(report.average, true));
  }
  for (auto& cr : card_rows) t.rows.push_back(std::move(cr));
  return t;
}

std::string RunoutTableModel::to_tsv() const {
  if (columns.empty()) return {};
  std::ostringstream os;
  for (size_t c = 0; c < columns.size(); ++c) {
    if (c) os << '\t';
    os << tsv_escape(columns[c].title);
  }
  os << '\n';
  for (const auto& r : rows) {
    os << tsv_escape(r.label);
    for (const auto& v : r.values) os << '\t' << tsv_escape(v);
    os << '\n';
  }
  return os.str();
}

// ---------------------------------------------------------------------------------------------------------
// Card-picker colouring & Runout Strip
// ---------------------------------------------------------------------------------------------------------

PickerMetricData build_picker_metrics(const RunoutReport& report, const RunoutGridOptions& opts) {
  PickerMetricData out;
  if (!report.status.ok() || opts.metric.kind == RunoutMetricKind::kStrategy) return out;

  const std::optional<double> avg_val = row_metric_value(report.average, opts.metric);
  const HeatScale scale = build_scale(report, opts.metric, opts.palette, avg_val.value_or(NAN));

  out.active = true;
  out.colors.assign(size_t(kDeckSize), Rgb{});
  out.text_colors.assign(size_t(kDeckSize), Rgb{});
  out.values.resize(size_t(kDeckSize));
  out.suffixes.resize(size_t(kDeckSize));

  bool any_val = false;
  for (int c = 0; c < kDeckSize; ++c) {
    if (size_t(c) >= report.rows.size() || !report.rows[size_t(c)].available) continue;
    const auto v = row_metric_value(report.rows[size_t(c)], opts.metric);
    if (!v) continue;
    any_val = true;
    const Rgb bg = scale.color(*v);
    out.colors[size_t(c)] = bg;
    out.text_colors[size_t(c)] = bg.legible_text();
    out.values[size_t(c)] = format_metric_value(*v, opts.metric, opts.format, opts.pot, true);
    out.suffixes[size_t(c)] = " · " + opts.metric.label + ": " +
                              format_metric_value(*v, opts.metric, opts.format, opts.pot, false);
  }
  if (!any_val) out.active = false;
  return out;
}

RunoutStripModel build_runout_strip(const RunoutReport& report, const RunoutGridOptions& opts, bool sort_by_value) {
  RunoutStripModel out;
  if (!report.status.ok()) return out;
  RunoutGridOptions no_filter = opts;
  no_filter.filter = {};
  const RunoutGridModel grid = build_runout_grid(report, no_filter);
  out.cards.reserve(size_t(grid.available_count));
  for (const auto& cell : grid.cells) {
    if (cell.available) out.cards.push_back(cell);
  }
  if (sort_by_value) {
    std::stable_sort(out.cards.begin(), out.cards.end(), [](const RunoutCell& a, const RunoutCell& b) {
      if (a.has_value != b.has_value) return a.has_value;
      if (a.value != b.value) return a.value > b.value;
      return a.card > b.card;
    });
  } else {
    // High-to-low rank order (A..2, ♠ ♥ ♦ ♣) for quick scanning in a horizontal strip.
    std::stable_sort(out.cards.begin(), out.cards.end(),
                     [](const RunoutCell& a, const RunoutCell& b) { return a.card > b.card; });
  }
  out.has_data = !out.cards.empty();
  out.summary = street_label(report.street) + " · " + opts.metric.short_label;
  if (grid.average.has_value) out.summary += " avg " + grid.average.value_text;
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// Async RunoutsModel
// ---------------------------------------------------------------------------------------------------------

struct RunoutsModel::Shared {
  std::atomic<uint64_t> latest_req{0};
  RunoutsModel* self = nullptr;  // UI thread only
  bool alive = true;             // UI thread only
};

RunoutsModel::RunoutsModel(UiPoster post_to_ui, QueryFn query_fn)
    : post_(std::move(post_to_ui)),
      query_fn_(std::move(query_fn)),
      shared_(std::make_shared<Shared>()),
      worker_(std::make_unique<QueryWorker>()) {
  shared_->self = this;
}

RunoutsModel::~RunoutsModel() {
  shared_->alive = false;
  shared_->latest_req.store(std::numeric_limits<uint64_t>::max());
  worker_.reset();
}

void RunoutsModel::notify() {
  if (on_changed) on_changed();
}

void RunoutsModel::clear_in_flight() {
  in_flight_source_.reset();
  in_flight_template_.clear();
  in_flight_key_ = 0;
  in_flight_fields_ = 0;
  in_flight_allow_stale_ = true;
}

void RunoutsModel::clear() {
  ++req_seq_;
  shared_->latest_req.store(req_seq_);
  cached_source_.reset();
  cached_key_ = 0;
  cached_template_path_.clear();
  template_path_.clear();
  report_.reset();
  report_fields_ = 0;
  clear_in_flight();
  loading_ = false;
  error_ = {};
  notify();
}

void RunoutsModel::request(SolutionRef source, const std::string& template_path, uint32_t fields, uint64_t cache_key,
                           bool allow_stale_values, bool force_refresh) {
  if (!source || template_path.empty()) {
    clear();
    return;
  }
  if (!source->capabilities().runouts) {
    clear();
    error_ = {Code::kUnsupported, "This engine does not support runout reports", template_path};
    notify();
    return;
  }

  const auto prev_src = cached_source_.lock();
  // Drop any cached report that belongs to a different solution or template so stale-street data is never
  // exposed to consumers or mistaken for a cache hit while the new template loads.
  if (report_ && (!prev_src || prev_src.get() != source.get() || cached_template_path_ != template_path ||
                  report_->template_path != template_path)) {
    cached_source_.reset();
    cached_key_ = 0;
    cached_template_path_.clear();
    report_.reset();
    report_fields_ = 0;
  }

  const bool cache_matches_target = prev_src && prev_src.get() == source.get() && report_ &&
                                    report_->status.ok() && cached_template_path_ == template_path &&
                                    report_->template_path == template_path && cache_key == cached_key_;
  const bool same_cache = !force_refresh && cache_matches_target && (fields & ~report_fields_) == 0;
  if (same_cache) {
    if (loading_) {
      ++req_seq_;
      shared_->latest_req.store(req_seq_);
      clear_in_flight();
      loading_ = false;
    }
    template_path_ = template_path;
    error_ = {};
    notify();
    return;
  }

  const auto inf_src = in_flight_source_.lock();
  const bool in_flight_matches_target = loading_ && inf_src && inf_src.get() == source.get() &&
                                        in_flight_template_ == template_path && in_flight_key_ == cache_key;
  const bool same_in_flight = !force_refresh && in_flight_matches_target &&
                              (fields & ~in_flight_fields_) == 0 &&
                              (allow_stale_values || !in_flight_allow_stale_);
  if (same_in_flight) {
    return;
  }

  uint32_t merged_fields = fields;
  if (cache_matches_target) merged_fields |= report_fields_;
  if (in_flight_matches_target) merged_fields |= in_flight_fields_;

  template_path_ = template_path;
  in_flight_source_ = source;
  in_flight_template_ = template_path;
  in_flight_key_ = cache_key;
  in_flight_fields_ = merged_fields;
  in_flight_allow_stale_ = allow_stale_values;
  loading_ = true;
  error_ = {};
  submit(std::move(source), template_path, merged_fields, cache_key, allow_stale_values, /*retries_left=*/3);
  notify();
}

void RunoutsModel::submit(SolutionRef source, const std::string& template_path, uint32_t fields, uint64_t cache_key,
                          bool allow_stale_values, int retries_left) {
  const uint64_t req = ++req_seq_;
  shared_->latest_req.store(req);
  ++queries_sent_;
  RunoutQuery q;
  q.path_template = template_path;
  q.fields = fields;
  // Share the solution's current watermark without raising it, so a Browser navigation preempts a long
  // runout scan cleanly (v02_e9.md §3) while never cancelling a Browser navigation.
  q.epoch = std::max<uint64_t>(1, source->cancel_watermark());
  q.allow_stale_values = allow_stale_values;

  worker_->submit([src = std::move(source), sh = shared_, post = post_, fn = query_fn_, q, req, cache_key,
                   retries_left] {
    auto rep = std::make_shared<RunoutReport>();
    if (req < sh->latest_req.load()) {
      rep->template_path = q.path_template;
      rep->status = {Code::kCancelled, "superseded", q.path_template};
    } else {
      *rep = fn ? fn(*src, q) : src->runouts(q);
    }
    post([sh, src, rep, q, req, cache_key, retries_left] {
      if (!sh->alive) return;
      RunoutsModel& m = *sh->self;
      if (req != m.req_seq_) return;
      if (rep->status.code == Code::kCancelled && retries_left > 0) {
        // Preempted by a concurrent Browser navigation; retry against the new watermark.
        m.submit(src, q.path_template, q.fields, cache_key, q.allow_stale_values, retries_left - 1);
        return;
      }
      m.loading_ = false;
      m.clear_in_flight();
      if (rep->status.ok()) {
        m.cached_source_ = src;
        m.cached_key_ = cache_key;
        m.cached_template_path_ = q.path_template;
        m.template_path_ = q.path_template;
        m.report_ = std::move(rep);
        m.report_fields_ = q.fields;
        m.error_ = {};
      } else if (rep->status.code != Code::kCancelled) {
        m.error_ = rep->status;
      }
      m.notify();
    });
  });
}

// ---------------------------------------------------------------------------------------------------------
// PL7e: group focus (docs/design/pl7e.md §3)
// ---------------------------------------------------------------------------------------------------------

namespace {
bool same_groups(const gs::api::CustomHandGroupVec& a, const gs::api::CustomHandGroupVec& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (a[i].name != b[i].name || a[i].expr != b[i].expr) return false;
  return true;
}
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
}  // namespace

bool RunoutFocusTarget::same(const RunoutFocusTarget& o) const {
  return key == o.key && hand_class == o.hand_class && label == o.label && seat == o.seat && filter == o.filter &&
         at_path == o.at_path && same_groups(custom_groups, o.custom_groups);
}

std::string runout_focus_actor_note() {
  return "the focused seat does not act here: actions are the acting seat's whole range";
}

std::string runout_focus_caption(const RunoutFocusTarget& t) { return "Focus: " + t.label; }

std::string runout_focus_tip(bool is_omaha) {
  const std::string n = hand_noun(is_omaha, true, false);
  return "Each card shows the group's " + n + " that are left once it is dealt: " + n +
         " holding the card drop out, so the count changes with the card.";
}

RunoutFocusCard query_runout_focus(gs::api::Solution& sol, const RunoutFocusTarget& t, const std::string& path,
                                   uint32_t fields, uint64_t epoch) {
  RunoutFocusCard out;
  out.done = true;
  const bool want_ev = (fields & gs::api::kValues) != 0, want_eq = (fields & gs::api::kEquity) != 0;
  if (!t.key.empty()) {  // PLO: one aggregate of the pinned row's hands
    using F = gs::api::HandTableField;
    gs::api::HandTableQuery q;
    q.path = path;
    q.seat = t.seat;
    q.within = t.key;
    q.within_at = t.at_path;  // the group as pinned: its hands are selected at the pin's node
    q.filter = t.filter;
    q.custom_groups = t.custom_groups;
    q.limit = 1;
    q.epoch = epoch;
    q.fields = uint32_t(F::kFreq);
    if (want_ev) q.fields |= uint32_t(F::kEv) | uint32_t(F::kActionEv);
    if (want_eq) q.fields |= uint32_t(F::kEquity);
    const gs::api::HandTablePage p = sol.query_hands(q);
    if (p.status.code == Code::kNotFound && p.status.location == "within") return out;  // no hand left: 0
    out.status = p.status;
    if (!p.status.ok()) return out;
    out.hands = p.totals.hands;
    out.reach = p.totals.reach;
    if ((p.available & uint32_t(F::kFreq)) && !p.actions.empty()) out.freq = p.totals.freq;
    if (p.available & uint32_t(F::kActionEv)) out.action_ev = p.totals.action_ev;
    if (p.available & uint32_t(F::kEv)) out.ev = p.totals.ev;
    if (p.available & uint32_t(F::kEquity)) out.equity = p.totals.equity;
    return out;
  }
  if (t.hand_class < 0 || t.hand_class >= kNumClasses) {
    out.status = {Code::kInvalidArgument, "no hand group to focus on", path};
    return out;
  }
  // NLHE: the class's combos of the seat in the target's 1,326-combo view.
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = gs::api::kReach | gs::api::kStrategy;
  if (want_ev) q.fields |= gs::api::kValues | gs::api::kActionValues;
  if (want_eq) q.fields |= gs::api::kEquity;
  if (want_ev || want_eq) q.fields |= gs::api::kMatchups;
  q.epoch = epoch;
  q.with_line = false;
  const gs::api::NodeView v = sol.node(q);
  out.status = v.status;
  if (!v.status.ok()) return out;
  constexpr size_t kN = size_t(gs::api::kNumCombos);
  const size_t s = size_t(std::max(0, t.seat));
  if (v.reach.size() < (s + 1) * kN || v.present.size() < (s + 1) * kN) {
    out.status = {Code::kUnsupported, "this node has no per-combo reach", path};
    return out;
  }
  const size_t na = v.header.actions.size();
  const bool acts = v.header.kind == gs::api::NodeKind::kDecision && v.header.actor == t.seat && na > 0 &&
                    v.strategy.size() >= na * kN;
  const bool aev = acts && want_ev && v.action_ev.size() >= na * kN;
  const bool ev = want_ev && v.ev.size() >= (s + 1) * kN;
  const bool eq = want_eq && v.equity.size() >= (s + 1) * kN;
  const bool mu = v.matchups.size() >= (s + 1) * kN;
  gs::api::DoubleVec freq(acts ? na : 0, 0.0), aev_num(aev ? na : 0, 0.0), aev_den(aev ? na : 0, 0.0);
  double ev_num = 0, eq_num = 0, w_sum = 0;
  const HandClassInfo& info = class_table()[size_t(t.hand_class)];
  for (int k = 0; k < info.count; ++k) {
    const size_t c = size_t(info.combos[size_t(k)]);
    const size_t i = s * kN + c;
    const double r = v.reach[i];
    if (!v.present[i] || !(r > 0)) continue;
    ++out.hands;
    out.reach += r;
    const double w = mu ? r * double(v.matchups[i]) : r;
    w_sum += w;
    if (ev) ev_num += w * double(v.ev[i]);
    if (eq) eq_num += w * double(v.equity[i]);
    for (size_t a = 0; a < freq.size(); ++a) {
      const double sa = v.strategy[a * kN + c];
      freq[a] += r * sa;
      if (aev) {
        aev_num[a] += w * sa * double(v.action_ev[a * kN + c]);
        aev_den[a] += w * sa;
      }
    }
  }
  if (out.hands == 0) return out;
  for (double& f : freq) f = out.reach > 0 ? f / out.reach : 0;
  out.freq = std::move(freq);
  if (aev) {
    out.action_ev.assign(na, kNaN);
    for (size_t a = 0; a < na; ++a)
      if (aev_den[a] > 0) out.action_ev[a] = aev_num[a] / aev_den[a];
  }
  if (ev && w_sum > 0) out.ev = ev_num / w_sum;
  if (eq && w_sum > 0) out.equity = eq_num / w_sum;
  return out;
}

RunoutReport focused_runout_report(const RunoutReport& base, const RunoutFocusTarget& t,
                                   const std::vector<RunoutFocusCard>& cards, bool* actor_actions) {
  RunoutReport r = base;
  // A focus seat that does not act at the target: the acting seat's (whole-range) actions stay.
  const bool keep_actions = base.target_kind == gs::api::NodeKind::kDecision && !base.actions.empty() &&
                            base.actor >= 0 && base.actor != t.seat;
  if (actor_actions) *actor_actions = keep_actions;
  int si = -1;
  for (size_t i = 0; i < r.seats.size(); ++i)
    if (r.seats[i].index == t.seat) si = int(i);
  if (si < 0 && t.seat >= 0 && size_t(t.seat) < r.seats.size()) si = t.seat;
  const size_t ns = r.seats.size();
  const size_t na = r.actions.size();
  double wsum = 0;
  for (RunoutRow& row : r.rows) {
    if (!row.available) continue;
    const RunoutFocusCard* c =
        row.card >= 0 && size_t(row.card) < cards.size() ? &cards[size_t(row.card)] : nullptr;
    const double base_w = row.weight * row.target_freq;
    const double seat_reach =
        si >= 0 && size_t(si) < row.seat_combos.size() ? row.seat_combos[size_t(si)] : 0.0;
    if (!keep_actions) {
      row.action_freq.clear();
      row.action_ev_avg.clear();
    }
    row.seat_ev.clear();
    row.seat_equity.clear();
    row.seat_combos.assign(ns, kNaN);
    row.target_freq = 1;
    row.weight = 0;
    if (!c || !c->done || !c->status.ok() || si < 0) {
      row.action_freq.clear();
      row.action_ev_avg.clear();
      continue;
    }
    row.seat_combos[size_t(si)] = c->reach;
    if (c->hands > 0) {
      if (!keep_actions && na > 0 && c->freq.size() == na) row.action_freq = c->freq;
      if (!keep_actions && na > 0 && c->action_ev.size() == na) row.action_ev_avg = c->action_ev;
      if (std::isfinite(c->ev)) {
        row.seat_ev.assign(ns, kNaN);
        row.seat_ev[size_t(si)] = c->ev;
      }
      if (std::isfinite(c->equity)) {
        row.seat_equity.assign(ns, kNaN);
        row.seat_equity[size_t(si)] = c->equity;
      }
    } else {
      row.action_freq.clear();  // no hand of the group here: nothing to show
      row.action_ev_avg.clear();
    }
    row.weight = seat_reach > 0 ? base_w * c->reach / seat_reach : 0;
    wsum += row.weight;
  }
  for (RunoutRow& row : r.rows)
    if (row.available) row.weight = wsum > 0 ? row.weight / wsum : 0;

  RunoutRow& a = r.average;
  a.target_freq = 1;
  a.weight = 1;
  a.seat_combos.assign(ns, kNaN);
  a.action_freq.clear();
  a.action_ev_avg.clear();
  a.seat_ev.clear();
  a.seat_equity.clear();
  if (si >= 0) {
    double reach = 0;
    for (const RunoutRow& row : r.rows)
      if (row.available && size_t(si) < row.seat_combos.size() && std::isfinite(row.seat_combos[size_t(si)]))
        reach += row.weight * row.seat_combos[size_t(si)];
    a.seat_combos[size_t(si)] = reach;
  }
  auto mean = [&](gs::api::DoubleVec& out, gs::api::DoubleVec RunoutRow::*field) {
    double w = 0;
    for (const RunoutRow& row : r.rows) {
      const gs::api::DoubleVec& v = row.*field;
      if (!row.available || v.empty() || !(row.weight > 0)) continue;
      if (out.empty()) out.assign(v.size(), 0.0);
      if (v.size() != out.size()) continue;
      for (size_t i = 0; i < v.size(); ++i) out[i] += row.weight * v[i];
      w += row.weight;
    }
    for (double& x : out) x = w > 0 ? x / w : kNaN;
  };
  mean(a.action_freq, &RunoutRow::action_freq);
  mean(a.action_ev_avg, &RunoutRow::action_ev_avg);
  mean(a.seat_ev, &RunoutRow::seat_ev);
  mean(a.seat_equity, &RunoutRow::seat_equity);
  return r;
}

struct RunoutFocusModel::Shared {
  std::atomic<uint64_t> latest_req{0};
  RunoutFocusModel* self = nullptr;  // UI thread only
  bool alive = true;                 // UI thread only
};

RunoutFocusModel::RunoutFocusModel(UiPoster post_to_ui, QueryFn query_fn)
    : post_(std::move(post_to_ui)),
      query_fn_(std::move(query_fn)),
      shared_(std::make_shared<Shared>()),
      worker_(std::make_unique<QueryWorker>()) {
  shared_->self = this;
}

RunoutFocusModel::~RunoutFocusModel() {
  shared_->alive = false;
  shared_->latest_req.store(std::numeric_limits<uint64_t>::max());
  worker_.reset();
}

void RunoutFocusModel::notify() {
  if (on_changed) on_changed();
}

void RunoutFocusModel::clear() {
  ++req_seq_;
  shared_->latest_req.store(req_seq_);
  const bool had = report_ != nullptr;
  source_.reset();
  report_.reset();
  target_ = {};
  fields_ = 0;
  cards_.clear();
  in_flight_.clear();
  done_ = total_ = 0;
  if (had) notify();
}

void RunoutFocusModel::request(SolutionRef source, std::shared_ptr<const RunoutReport> report,
                               const RunoutFocusTarget& target, uint32_t fields) {
  if (!source || !report || !report->status.ok() || !target.valid()) {
    clear();
    return;
  }
  const auto cur = source_.lock();
  if (cur && cur.get() == source.get() && report_ == report && target_.same(target) && (fields & ~fields_) == 0) {
    // The same request: keep its answers; a card whose query was preempted too often goes out again.
    for (int c = kDeckSize - 1; c >= 0; --c)
      if (size_t(c) < report_->rows.size() && !cards_[size_t(c)].done && !in_flight_[size_t(c)]) {
        const RunoutRow& row = report_->rows[size_t(c)];
        if (row.available && row.card == c) submit(source, c, row.path, kFocusRetries);
      }
    return;
  }
  ++req_seq_;
  shared_->latest_req.store(req_seq_);
  source_ = source;
  report_ = std::move(report);
  target_ = target;
  fields_ = fields;
  cards_.assign(size_t(kDeckSize), RunoutFocusCard{});
  in_flight_.assign(size_t(kDeckSize), 0);
  done_ = total_ = 0;
  for (const RunoutRow& row : report_->rows)
    if (row.available && row.card >= 0 && row.card < kDeckSize) ++total_;
  // High cards first, the strip's reading order.
  for (int c = kDeckSize - 1; c >= 0; --c) {
    if (size_t(c) >= report_->rows.size()) continue;
    const RunoutRow& row = report_->rows[size_t(c)];
    if (row.available && row.card == c) submit(source, c, row.path, kFocusRetries);
  }
  notify();
}

void RunoutFocusModel::submit(const SolutionRef& source, int card, const std::string& path, int retries_left) {
  const uint64_t req = req_seq_;
  ++queries_sent_;
  if (card >= 0 && size_t(card) < in_flight_.size()) in_flight_[size_t(card)] = 1;
  worker_->submit([src = source, sh = shared_, post = post_, fn = query_fn_, target = target_, fields = fields_, card,
                   path, req, retries_left] {
    if (req < sh->latest_req.load()) return;  // superseded (the UI side drops the request's state)
    // The solution's watermark when this card's query starts, not raised: a Browser navigation (or a live
    // solve's refresh) preempts the card in flight only (QueryQueue epochs), never the ones still queued.
    const uint64_t epoch = std::max<uint64_t>(1, src->cancel_watermark());
    RunoutFocusCard c = fn ? fn(*src, target, path, fields, epoch) : query_runout_focus(*src, target, path, fields, epoch);
    post([sh, src, c = std::move(c), card, path, req, retries_left]() mutable {
      if (!sh->alive) return;
      RunoutFocusModel& m = *sh->self;
      if (req != m.req_seq_ || card < 0 || size_t(card) >= m.cards_.size() || m.cards_[size_t(card)].done) return;
      if (c.status.code == Code::kCancelled) {
        // Preempted: again at the watermark of its next start. Not an answer: past the retries the card stays
        // not done (and loading) until the next request() of the same focus sends it again.
        if (retries_left > 0)
          m.submit(src, card, path, retries_left - 1);
        else
          m.in_flight_[size_t(card)] = 0;
        return;
      }
      m.in_flight_[size_t(card)] = 0;
      c.done = true;
      m.cards_[size_t(card)] = std::move(c);
      ++m.done_;
      m.notify();
    });
  });
}

}  // namespace gs::app
