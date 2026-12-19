#include "app/plo_compare.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include "app/cards.hpp"
#include "app/line_view.hpp"

namespace gs::app {

namespace {

using gs::api::HandTableField;
using gs::api::HandTablePage;
using gs::api::HandTableRow;

constexpr const char* kDash = "–";

bool has(uint32_t available, HandTableField f) { return (available & uint32_t(f)) != 0; }

std::string signed_points(double d) {  // a frequency change in points: "+15.0", "−4.2", "0.0"
  const std::string v = NumberFormat::fixed(std::abs(d), 1);
  if (d >= 0.05) return "+" + v;
  if (d <= -0.05) return "−" + v;
  return "0.0";
}

std::string signed_ev(double d, double pot, const NumberFormat& f) {
  const std::string v = f.ev(std::abs(d), pot);
  if (d > 1e-4) return "+" + v;
  if (d < -1e-4) return "−" + v;
  return v;
}

// "AsAhKsKh" with every suit s replaced by p[s], cards high first (the engine's hole-card order); "" when malformed.
std::string permuted_hand(const std::string& text, const std::array<uint8_t, 4>& p) {
  std::string t = text;
  if (const size_t sp = t.find(' '); sp != std::string::npos) t = t.substr(0, sp);
  if (t.empty() || t.size() % 2 != 0) return {};
  std::vector<int> cards;
  for (size_t i = 0; i < t.size(); i += 2) {
    const auto c = parse_card(std::string_view(t).substr(i, 2));
    if (!c) return {};
    cards.push_back(make_card(card_rank(*c), p[size_t(card_suit(*c)) & 3]));
  }
  std::sort(cards.begin(), cards.end(), std::greater<int>());
  std::string out;
  for (int c : cards) out += card_name(c);
  return out;
}

std::string canonical_hand(const std::string& text) { return permuted_hand(text, {0, 1, 2, 3}); }

HeatScale diverging(double max_abs, double fallback, HeatScale::Palette palette) {
  HeatScale sc;
  sc.palette = palette;
  sc.kind = HeatScale::Kind::kDiverging;
  if (!(max_abs > 1e-9)) max_abs = fallback;
  sc.lower = -max_abs;
  sc.centre = 0.0;
  sc.upper = max_abs;
  return sc;
}

}  // namespace

gs::api::HandTableQuery plo_compare_hand_query(const std::string& path, int seat, const PloCompareQuery& q) {
  gs::api::HandTableQuery h;
  h.path = path;
  h.seat = seat;
  // The top level of the chain: query_hands groups by group_by[0] (the deeper keys only shape `within` values).
  h.group_by = q.chain;
  h.within = q.within;
  h.filter = q.filter;
  h.custom_groups = q.custom_groups;
  h.sort_key = "reach";
  h.descending = true;
  h.offset = 0;
  h.limit = kPloCompareRowLimit;
  h.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
  return h;
}

PloComparePages fetch_plo_compare(const gs::api::Solution& before, const std::string& before_path, int before_seat,
                                  const gs::api::Solution& after, const std::string& after_path, int after_seat,
                                  const PloCompareQuery& q) {
  PloComparePages out;
  out.before = before.query_hands(plo_compare_hand_query(before_path, before_seat, q));
  out.after = after.query_hands(plo_compare_hand_query(after_path, after_seat, q));
  if (!out.before.status.ok())
    out.status = out.before.status;
  else if (!out.after.status.ok())
    out.status = out.after.status;
  return out;
}

gs::api::NodeView plo_range_node(const gs::api::Solution& sol, const std::string& path,
                                 const gs::api::NodeView& shape, const PloCompareQuery& q) {
  gs::api::NodeView v;
  v.header = shape.header;
  v.header.path = path;
  v.seats = shape.seats;
  v.live_seats = shape.live_seats;
  v.hand_space = shape.hand_space;
  v.flags.abstracted = true;
  v.values_estimated = true;
  const size_t n = shape.seats.size();
  v.seat_ev.assign(n, 0.0);
  v.seat_equity.assign(n, 0.0);
  v.seat_combos.assign(n, 0.0);
  for (size_t r = 0; r < n; ++r) {
    gs::api::HandTableQuery h;
    h.path = path;
    h.seat = int(shape.seats[r].index);
    h.within = q.within;
    h.filter = q.filter;
    h.custom_groups = q.custom_groups;
    h.limit = 1;
    h.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) | uint32_t(HandTableField::kEquity);
    const HandTablePage p = sol.query_hands(h);
    if (!p.status.ok()) {
      v.status = p.status;
      return v;
    }
    if (has(p.available, HandTableField::kEv)) v.seat_ev[r] = p.totals.ev;
    if (has(p.available, HandTableField::kEquity)) v.seat_equity[r] = p.totals.equity;
    v.seat_combos[r] = p.totals.combos;
    if (int(r) == shape.header.actor && has(p.available, HandTableField::kFreq)) {
      v.action_freq.assign(v.header.actions.size(), 0.0);
      for (size_t i = 0; i < p.actions.size() && i < p.totals.freq.size(); ++i)
        for (size_t j = 0; j < v.header.actions.size(); ++j)
          if (v.header.actions[j].token == p.actions[i]) v.action_freq[j] = p.totals.freq[i];
    }
  }
  return v;
}

void PloCompareModel::set_pages(const gs::api::NodeView& before, const gs::api::NodeView& after,
                                const PloComparePages& pages, std::string before_label, std::string after_label,
                                const std::array<uint8_t, 4>& before_to_after_suits) {
  before_ = before;
  after_ = after;
  pages_ = pages;
  suits_ = before_to_after_suits;
  before_label_ = std::move(before_label);
  after_label_ = std::move(after_label);
  status_ = pages.status;
  valid_ = status_.ok();
  rebuild();
}

void PloCompareModel::clear() {
  valid_ = false;
  status_ = {};
  pages_ = {};
  columns_.clear();
  rows_.clear();
}

void PloCompareModel::set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format) {
  palette_ = palette;
  band_order_ = band_order;
  format_ = format;
  rebuild();
}

void PloCompareModel::sort_by(const std::string& key) {
  if (key == sort_key_) {
    sort_desc_ = !sort_desc_;
  } else {
    sort_key_ = key;
    sort_desc_ = key != "label";  // names A→Z, numbers largest first
  }
  resort();
}

void PloCompareModel::set_sort(const std::string& key, bool descending) {
  sort_key_ = key;
  sort_desc_ = descending;
  resort();
}

std::string PloCompareModel::caption() const {
  if (!valid_) return {};
  bool bucketed = before_.flags.abstracted;
  for (const auto& r : pages_.before.rows) bucketed = bucketed || r.bucket >= 0;
  return bucketed ? kBlueprintCaption : std::string();
}

std::string PloCompareModel::heading() const {
  if (!valid_) return "Compare with Blueprint";
  const size_t n = rows_.size();
  return std::to_string(n) + (n == 1 ? " group" : " groups") + " · " + before_label_ + " → " + after_label_;
}

void PloCompareModel::rebuild() {
  columns_.clear();
  rows_.clear();
  if (!valid_) return;
  const HandTablePage& b = pages_.before;
  const HandTablePage& a = pages_.after;
  const double pot = double(before_.header.pot > 0 ? before_.header.pot : after_.header.pot);

  // Columns: the union of the two sides' actions by token, in the before side's band order, then after-only ones.
  auto token_index = [](const gs::api::StringVec& v, const std::string& t) {
    for (size_t i = 0; i < v.size(); ++i)
      if (v[i] == t) return int(i);
    return -1;
  };
  auto node_action = [](const gs::api::NodeView& n, const std::string& token) -> const gs::api::Action* {
    for (const auto& x : n.header.actions)
      if (x.token == token) return &x;
    return nullptr;
  };
  gs::api::ActionVec acts;  // for colours and band order
  std::vector<bool> known;  // a node of either side has the action (its label and size)
  std::vector<std::string> tokens;
  for (const auto& t : b.actions) tokens.push_back(t);
  for (const auto& t : a.actions)
    if (token_index(b.actions, t) < 0) tokens.push_back(t);
  for (const auto& t : tokens) {
    const gs::api::Action* x = node_action(before_, t);
    if (!x) x = node_action(after_, t);
    gs::api::Action act;
    if (x) act = *x;
    known.push_back(x != nullptr);
    act.token = t;
    if (act.label.empty()) act.label = t;
    acts.push_back(std::move(act));
  }
  const auto colors = palette_.colors(acts);
  const auto inks = palette_.label_inks(acts);
  for (int i : band_permutation(acts, band_order_)) {
    PloCompareColumn c;
    c.token = tokens[size_t(i)];
    c.label = known[size_t(i)] ? sized_action_label(acts[size_t(i)], format_) : c.token;
    c.color = size_t(i) < colors.size() ? colors[size_t(i)] : Rgb{};
    c.ink = size_t(i) < inks.size() ? inks[size_t(i)] : Rgb{};
    c.before_action = token_index(b.actions, c.token);
    c.after_action = token_index(a.actions, c.token);
    columns_.push_back(std::move(c));
  }

  // Join by key; leaf rows ("hand" level) by their cards in the blueprint's suits.
  const std::array<uint8_t, 4> back = [&] {
    std::array<uint8_t, 4> q{};
    for (uint8_t s = 0; s < 4; ++s) q[suits_[s] & 3] = s;
    return q;
  }();
  auto join_key = [&](const HandTableRow& r, bool after_side) {
    if (r.leaf) {
      const std::string h = after_side ? permuted_hand(r.label, back) : canonical_hand(r.label);
      if (!h.empty()) return "hand:" + h;
    }
    return r.key;
  };
  struct Pair {
    const HandTableRow* b = nullptr;
    const HandTableRow* a = nullptr;
    std::string after_label;
  };
  std::vector<std::string> order;
  std::map<std::string, Pair> joined;
  for (const auto& r : b.rows) {
    const std::string k = join_key(r, false);
    auto [it, fresh] = joined.try_emplace(k);
    if (fresh) order.push_back(k);
    it->second.b = &r;
  }
  for (const auto& r : a.rows) {
    const std::string k = join_key(r, true);
    auto [it, fresh] = joined.try_emplace(k);
    if (fresh) order.push_back(k);
    it->second.a = &r;
    if (r.leaf) it->second.after_label = permuted_hand(r.label, back);
  }

  const bool b_freq = has(b.available, HandTableField::kFreq);
  const bool a_freq = has(a.available, HandTableField::kFreq);
  const bool b_ev = has(b.available, HandTableField::kEv);
  const bool a_ev = has(a.available, HandTableField::kEv);
  const double b_total = b.totals.reach > 0 ? b.totals.reach : 0.0;
  const double a_total = a.totals.reach > 0 ? a.totals.reach : 0.0;

  double max_points = 0, max_ev = 0;
  for (const auto& k : order) {
    const Pair& p = joined[k];
    PloCompareRow row;
    row.key = k;
    row.label = p.b ? p.b->label : !p.after_label.empty() ? p.after_label : p.a->label;
    row.in_before = p.b != nullptr;
    row.in_after = p.a != nullptr;
    row.range_before_value = p.b && b_total > 0 ? p.b->reach / b_total : 0.0;
    row.range_after_value = p.a && a_total > 0 ? p.a->reach / a_total : 0.0;
    row.range_before = p.b && b_total > 0 ? NumberFormat::percent(row.range_before_value) : kDash;
    row.range_after = p.a && a_total > 0 ? NumberFormat::percent(row.range_after_value) : kDash;
    for (const auto& c : columns_) {
      PloCompareCell cell;
      std::optional<double> bv, av;
      if (p.b && b_freq && c.before_action >= 0 && size_t(c.before_action) < p.b->freq.size())
        bv = p.b->freq[size_t(c.before_action)];
      if (p.a && a_freq && c.after_action >= 0 && size_t(c.after_action) < p.a->freq.size())
        av = p.a->freq[size_t(c.after_action)];
      // An action one side does not have is played 0% there (both sides have rows for the hands).
      if (!bv && p.b && b_freq && c.before_action < 0) bv = 0.0;
      if (!av && p.a && a_freq && c.after_action < 0) av = 0.0;
      cell.before = bv ? NumberFormat::percent(*bv, 0) : kDash;
      cell.after = av ? NumberFormat::percent(*av, 0) : kDash;
      if (bv && av && std::isfinite(*bv) && std::isfinite(*av)) {
        cell.has_delta = true;
        cell.delta_value = (*av - *bv) * 100.0;
        cell.delta = signed_points(cell.delta_value);
        max_points = std::max(max_points, std::abs(cell.delta_value));
        row.shift = std::max(row.shift, std::abs(*av - *bv));
      } else {
        cell.delta = kDash;
      }
      row.actions.push_back(std::move(cell));
    }
    row.shift_text = NumberFormat::percent(row.shift, 0);
    std::optional<double> bev, aev;
    if (p.b && b_ev && std::isfinite(p.b->ev)) bev = p.b->ev;
    if (p.a && a_ev && std::isfinite(p.a->ev)) aev = p.a->ev;
    row.ev.before = bev ? format_.ev(*bev, pot) : kDash;
    row.ev.after = aev ? format_.ev(*aev, pot) : kDash;
    if (bev && aev) {
      row.ev.has_delta = true;
      row.ev.delta_value = *aev - *bev;
      row.ev.delta = signed_ev(row.ev.delta_value, pot, format_);
      max_ev = std::max(max_ev, std::abs(row.ev.delta_value));
    } else {
      row.ev.delta = kDash;
    }
    rows_.push_back(std::move(row));
  }

  // CompareMode::kEvDiff's diverging heat, one scale per kind of change.
  freq_scale_ = diverging(max_points, 10.0, palette_.heat);
  ev_scale_ = diverging(max_ev, std::max(1.0, pot * 0.05), palette_.heat);
  for (auto& r : rows_) {
    for (auto& c : r.actions)
      if (c.has_delta) {
        c.heat = freq_scale_.color(c.delta_value);
        c.ink = c.heat.legible_text();
      }
    if (r.ev.has_delta) {
      r.ev.heat = ev_scale_.color(r.ev.delta_value);
      r.ev.ink = r.ev.heat.legible_text();
    }
  }
  resort();
}

void PloCompareModel::resort() {
  const std::string& k = sort_key_;
  const bool desc = sort_desc_;
  int col = -1;
  if (k.rfind("freq:", 0) == 0) {
    try {
      col = std::stoi(k.substr(5));
    } catch (...) {
      col = -1;
    }
  }
  auto value = [&](const PloCompareRow& r) -> std::optional<double> {
    if (k == "range") return r.in_after ? r.range_after_value : r.range_before_value;
    if (k == "ev") return r.ev.has_delta ? std::optional<double>(r.ev.delta_value) : std::nullopt;
    if (col >= 0) {
      if (size_t(col) < r.actions.size() && r.actions[size_t(col)].has_delta) return r.actions[size_t(col)].delta_value;
      return std::nullopt;
    }
    return r.shift;  // "shift" and unknown keys
  };
  std::stable_sort(rows_.begin(), rows_.end(), [&](const PloCompareRow& x, const PloCompareRow& y) {
    if (k == "label") return desc ? x.label > y.label : x.label < y.label;
    const auto vx = value(x), vy = value(y);
    if (vx.has_value() != vy.has_value()) return vx.has_value();  // rows without the value last
    if (!vx) return false;
    if (*vx != *vy) return desc ? *vx > *vy : *vx < *vy;
    // Ties (e.g. no shift): the larger share of the range first.
    return std::max(x.range_before_value, x.range_after_value) > std::max(y.range_before_value, y.range_after_value);
  });
}

std::string PloCompareModel::tsv() const {
  std::string out = "Hand\t%Rng " + before_label_ + "\t%Rng " + after_label_;
  for (const auto& c : columns_)
    out += "\t" + c.label + " " + before_label_ + "\t" + c.label + " " + after_label_ + "\t" + c.label + " Δ";
  out += "\tEV " + before_label_ + "\tEV " + after_label_ + "\tEV Δ\n";
  for (const auto& r : rows_) {
    out += r.label + "\t" + r.range_before + "\t" + r.range_after;
    for (const auto& c : r.actions) out += "\t" + c.before + "\t" + c.after + "\t" + c.delta;
    out += "\t" + r.ev.before + "\t" + r.ev.after + "\t" + r.ev.delta + "\n";
  }
  return out;
}

}  // namespace gs::app
