#include "app/view_state.hpp"

#include <array>
#include <charconv>

namespace gs::app {

namespace {
constexpr std::array<std::string_view, 7> kModes = {"strategy", "strategy_ev", "ev",        "equity",
                                                    "eqr",      "range",       "compare_ev"};
constexpr std::array<std::string_view, 3> kUnits = {"chips", "pct", "bb"};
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
      if (val == "all")
        v.grid = {GridSelection::Kind::kAll, 0};
      else if (r.ec == std::errc() && r.ptr == val.data() + val.size() && seat >= 0)
        v.grid = {GridSelection::Kind::kSeat, seat};
      else
        v.grid = {};
    } else if (key == "units") {
      v.units = val == "pct" ? Units::kPotPercent : val == "bb" ? Units::kBigBlinds : Units::kChips;
    } else {
      v.extra.emplace_back(std::string(key), std::string(val));
    }
  }
  return v;
}

}  // namespace gs::app
