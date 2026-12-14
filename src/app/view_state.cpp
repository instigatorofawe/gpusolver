#include "app/view_state.hpp"

#include <array>
#include <cctype>
#include <charconv>

namespace gs::app {

namespace {
constexpr std::array<std::string_view, 8> kModes = {"strategy", "strategy_ev", "ev",         "equity",
                                                    "eqr",      "range",       "compare_ev", "strategy_react"};
constexpr std::array<std::string_view, 3> kUnits = {"chips", "pct", "bb"};

std::string encode_value(std::string_view v) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string o;
  for (const unsigned char c : v) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == ':')
      o += char(c);
    else
      o += '%', o += kHex[c >> 4], o += kHex[c & 15];
  }
  return o;
}
std::string decode_value(std::string_view v) {
  auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
  std::string o;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == '%' && i + 2 < v.size() && hex(v[i + 1]) >= 0 && hex(v[i + 2]) >= 0) {
      o += char(hex(v[i + 1]) * 16 + hex(v[i + 2]));
      i += 2;
    } else {
      o += v[i] == '+' ? ' ' : v[i];
    }
  }
  return o;
}
}  // namespace

std::string_view mode_name(ViewMode m) { return kModes[size_t(m)]; }

std::optional<ViewMode> mode_from_name(std::string_view s) {
  for (size_t i = 0; i < kModes.size(); ++i)
    if (kModes[i] == s) return ViewMode(i);
  return std::nullopt;
}

std::string ViewState::encode() const {
  std::string s = "tab=";
  s += tab == Tab::kBrowser ? "browser" : "tree";
  s += "&mode=";
  s += mode_name(mode);
  s += "&grid=";
  s += grid.kind == GridSelection::Kind::kActor ? "actor"
       : grid.kind == GridSelection::Kind::kAll ? "all"
                                                : std::to_string(grid.seat);
  s += "&units=";
  s += kUnits[size_t(units)];
  if (!filter.picks.empty()) {
    std::string p;
    for (const auto& x : filter.picks)
      p += (p.empty() ? "" : ",") + encode_value(std::string(x.negated ? "!" : "") + x.row);
    s += "&picks=" + p;
  } else if (!filter.typed.empty()) {
    s += "&expr=" + encode_value(filter.typed);
  }
  if (!filter.suits.empty()) {
    std::string p;
    for (const uint8_t m : filter.suits) p += (p.empty() ? "" : ",") + std::to_string(int(m));
    s += "&suits=" + p;
  }
  if (!filter.hand_expr.empty()) s += "&hand=" + encode_value(filter.hand_expr);  // PL6
  if (filter.suit_classes != 0) s += "&sc=" + std::to_string(int(filter.suit_classes));  // PL7c
  if (line_freq_overlay) s += "&lfo=1";
  if (runout_strip) s += "&rstrip=1";
  if (double_grid) s += "&dbl=1";
  if (size_grouping != SizeGrouping::kAll) {
    s += "&group=";
    s += size_grouping_name(size_grouping);
  }
  for (const auto& [k, v] : extra) s += "&" + k + "=" + v;
  return s;
}

ViewState ViewState::decode(std::string_view q) {
  ViewState v;
  while (!q.empty()) {
    const size_t amp = q.find('&');
    const std::string_view item = q.substr(0, amp);
    q = amp == std::string_view::npos ? std::string_view{} : q.substr(amp + 1);
    if (item.empty()) continue;
    const size_t eq = item.find('=');
    const std::string_view key = item.substr(0, eq);
    const std::string_view val = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
    if (key == "tab") {
      v.tab = val == "browser" ? Tab::kBrowser : Tab::kTree;
    } else if (key == "mode") {
      v.mode = mode_from_name(val).value_or(ViewMode::kStrategy);
    } else if (key == "grid") {
      int seat = 0;
      const auto r = std::from_chars(val.data(), val.data() + val.size(), seat);
      if (val == "all") {
        v.grid = {GridSelection::Kind::kAll, 0};
        v.double_grid = true;
      } else if (r.ec == std::errc() && r.ptr == val.data() + val.size() && seat >= 0)
        v.grid = {GridSelection::Kind::kSeat, seat};
      else
        v.grid = {};
    } else if (key == "units") {
      v.units = val == "pct" ? Units::kPotPercent : val == "bb" ? Units::kBigBlinds : Units::kChips;
    } else if (key == "picks") {
      // Each id is encoded on its own (a custom group's name may hold ','); an id the explorer no longer has
      // drops out of the expression (row_term).
      const std::string_view all = val;
      size_t a = 0;
      while (a <= all.size()) {
        const size_t c = all.find(',', a);
        std::string id = decode_value(all.substr(a, c == std::string_view::npos ? std::string_view::npos : c - a));
        RowPick p;
        if (id.starts_with("!")) p.negated = true, id.erase(0, 1);
        if (!row_group(id).empty()) p.row = std::move(id), v.filter.picks.push_back(std::move(p));
        if (c == std::string_view::npos) break;
        a = c + 1;
      }
    } else if (key == "expr") {
      v.filter.typed = decode_value(val);
    } else if (key == "hand") {
      v.filter.hand_expr = decode_value(val);
    } else if (key == "sc") {
      int m = 0;
      const auto r = std::from_chars(val.data(), val.data() + val.size(), m);
      if (r.ec == std::errc() && r.ptr == val.data() + val.size() && m >= 0 && m <= 63)
        v.filter.suit_classes = uint8_t(m);
    } else if (key == "suits") {
      std::string_view rest = val;
      while (!rest.empty()) {
        const size_t c = rest.find(',');
        const std::string_view item = rest.substr(0, c);
        int m = 0;
        const auto r = std::from_chars(item.data(), item.data() + item.size(), m);
        v.filter.suits.push_back(r.ec == std::errc() && m >= 0 && m <= 15 ? uint8_t(m) : 0);
        rest = c == std::string_view::npos ? std::string_view{} : rest.substr(c + 1);
      }
      while (!v.filter.suits.empty() && v.filter.suits.back() == 0) v.filter.suits.pop_back();
    } else if (key == "lfo") {
      v.line_freq_overlay = (val == "1" || val == "true");
    } else if (key == "rstrip") {
      v.runout_strip = (val == "1" || val == "true");
    } else if (key == "dbl") {
      v.double_grid = (val == "1" || val == "true");
    } else if (key == "group") {
      v.size_grouping = size_grouping_from_name(val).value_or(SizeGrouping::kAll);
    } else {
      v.extra.emplace_back(std::string(key), std::string(val));
    }
  }
  return v;
}

}  // namespace gs::app
