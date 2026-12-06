#include "app/pk_line.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app/cards.hpp"
#include "app/pk_cards.hpp"

namespace gs::app {

std::string unit_action_label(const gs::api::Action& a, const NumberFormat& f, double pot) {
  using gs::api::ActionKind;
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
      return std::string(name) + " " + std::to_string(std::lround(a.pot_fraction * 100)) + "%";
    case Units::kBigBlinds:
      return std::string(name) + " " + f.amount(double(a.street_to), pot);
  }
  return a.label;
}

namespace {

std::vector<std::string> split_path(const std::string& p) {
  std::vector<std::string> out;
  if (p.empty() || p == "-") return out;
  size_t start = 0;
  while (start <= p.size()) {
    const size_t slash = p.find('/', start);
    out.push_back(p.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return out;
}

const char* street_title(gs::api::Street s) {
  switch (s) {
    case gs::api::Street::kPreflop:
      return "FLOP";
    case gs::api::Street::kFlop:
      return "TURN";
    case gs::api::Street::kTurn:
      return "RIVER";
    case gs::api::Street::kRiver:
      return "RIVER";
  }
  return "CARD";
}

}  // namespace

std::vector<LineBox> line_boxes(const gs::api::NodeHeaderVec& line, const gs::api::SeatVec& seats,
                                const std::string& resolved_path, const ActionPalette& palette,
                                BandOrder order, const NumberFormat& format) {
  using gs::api::NodeKind;
  std::vector<LineBox> out;
  const std::vector<std::string> resolved = split_path(resolved_path);
  for (size_t i = 0; i < line.size(); ++i) {
    const gs::api::NodeHeader& h = line[i];
    LineBox b;
    b.path = h.path;
    b.current = i + 1 == line.size();
    switch (h.kind) {
      case NodeKind::kDecision: {
        b.kind = LineBox::Kind::kDecision;
        std::string role = "Seat " + std::to_string(h.actor + 1);
        for (const auto& s : seats)
          if (s.index == h.actor) role = s.role.empty() ? s.id : s.role;
        b.title = role + " " + format.amount(double(h.pot), double(h.pot));
        const std::vector<Rgb> colors = palette.colors(h.actions);
        std::string desc;
        for (const int a : band_permutation(h.actions, order)) {
          LineEntry e;
          e.action = a;
          e.label = unit_action_label(h.actions[size_t(a)], format, double(h.pot));
          e.color = colors[size_t(a)];
          if (size_t(a) < h.action_freq.size()) {
            e.freq = float(h.action_freq[size_t(a)]);
            e.freq_text = NumberFormat::percent(h.action_freq[size_t(a)], 0);
          }
          e.taken = !b.current && h.taken == a;
          if (!desc.empty()) desc += ", ";
          desc += e.label + (e.freq_text.empty() ? "" : " " + e.freq_text) + (e.taken ? " (taken)" : "");
          b.entries.push_back(std::move(e));
        }
        b.description = b.title + (desc.empty() ? "" : ": " + desc);
        break;
      }
      case NodeKind::kChance: {
        b.kind = LineBox::Kind::kChance;
        b.title = street_title(h.street);
        std::string street = b.title;
        std::transform(street.begin() + 1, street.end(), street.begin() + 1,
                       [](char c) { return char(std::tolower(static_cast<unsigned char>(c))); });
        if (i + 1 < line.size() && line[i + 1].board.size() > h.board.size()) {
          b.card_index = line[i + 1].board.back();
          b.card = card_face(b.card_index);
          // The deal's token is the last token of the next node's path; under isomorphism the resolved path
          // carries the solved card at the same position.
          const std::vector<std::string> next = split_path(line[i + 1].path);
          const size_t pos = next.size() - 1;
          if (!next.empty() && pos < resolved.size() && resolved[pos] != next[pos] && resolved[pos].size() >= 3) {
            b.isomorphic = true;
            if (auto c = parse_card(resolved[pos].substr(1))) b.description = street + " " + b.card + ", solved as " + card_face(*c);
          }
          if (b.description.empty()) b.description = street + " " + b.card;
        } else {
          b.description = street + ": choose a card";
        }
        break;
      }
      case NodeKind::kTerminalFold:
        b.kind = LineBox::Kind::kTerminal;
        b.title = "FOLD";
        b.description = "Fold, pot " + format.amount(double(h.pot), double(h.pot));
        break;
      case NodeKind::kTerminalShowdown:
        b.kind = LineBox::Kind::kTerminal;
        b.title = "SHOWDOWN";
        b.description = "Showdown, pot " + format.amount(double(h.pot), double(h.pot));
        break;
    }
    out.push_back(std::move(b));
  }
  return out;
}

std::vector<Point> sparkline_points(const std::vector<double>& xs, const std::vector<double>& ys, bool log_scale) {
  const size_t n = std::min(xs.size(), ys.size());
  std::vector<Point> out;
  if (n == 0) return out;
  const bool use_log = log_scale && std::all_of(ys.begin(), ys.begin() + std::ptrdiff_t(n), [](double y) { return y > 0; });
  std::vector<double> ty(n);
  for (size_t i = 0; i < n; ++i) ty[i] = use_log ? std::log10(ys[i]) : ys[i];
  const auto [x0, x1] = std::minmax_element(xs.begin(), xs.begin() + std::ptrdiff_t(n));
  const auto [y0, y1] = std::minmax_element(ty.begin(), ty.end());
  out.reserve(n);
  for (size_t i = 0; i < n; ++i)
    out.push_back({*x1 > *x0 ? (xs[i] - *x0) / (*x1 - *x0) : 0.5, *y1 > *y0 ? (ty[i] - *y0) / (*y1 - *y0) : 0.5});
  return out;
}

SparklinePath sparkline_path(const std::vector<double>& xs, const std::vector<double>& ys, bool log_scale,
                             const double* target, double aspect) {
  SparklinePath p;
  p.view_width = 100.0 * (aspect > 0.01 ? aspect : 1.0);
  const size_t n = std::min(xs.size(), ys.size());
  if (n == 0) {
    p.description = "No data";
    return p;
  }
  std::vector<double> sx(xs.begin(), xs.begin() + std::ptrdiff_t(n)), sy(ys.begin(), ys.begin() + std::ptrdiff_t(n));
  if (target) {  // one scale for the series and the target line
    sx.push_back(sx.back());
    sy.push_back(*target);
  }
  const std::vector<Point> pts = sparkline_points(sx, sy, log_scale);
  const double w = p.view_width;
  auto vx = [w](double x) { return x * w; };
  auto vy = [](double y) { return (1.0 - y) * 98.0 + 1.0; };  // 1 px of air at the top and bottom
  char buf[64];
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(buf, sizeof buf, "%s%.2f %.2f ", i == 0 ? "M " : "L ", vx(pts[i].x), vy(pts[i].y));
    p.commands += buf;
  }
  if (n == 1) {  // a single point: a short flat stroke so the path is not empty
    std::snprintf(buf, sizeof buf, "L %.2f %.2f ", vx(pts[0].x) + 0.5, vy(pts[0].y));
    p.commands += buf;
  }
  if (!p.commands.empty()) p.commands.pop_back();
  p.last_x = vx(pts[n - 1].x);
  p.last_y = vy(pts[n - 1].y);
  if (target) p.target_y = vy(pts.back().y);
  std::snprintf(buf, sizeof buf, "%.3g", ys[n - 1]);
  p.description = std::string("Trend, latest ") + buf;
  return p;
}

}  // namespace gs::app
