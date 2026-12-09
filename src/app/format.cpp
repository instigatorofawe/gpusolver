#include "app/format.hpp"

#include <cmath>
#include <cstdio>
#include <nlohmann/json.hpp>

namespace gs::app {

std::string NumberFormat::fixed(double v, int decimals) {
  if (!std::isfinite(v)) return "-";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
  std::string s = buf;
  if (s.find_first_not_of("-0.") == std::string::npos && s[0] == '-') s.erase(0, 1);  // "-0.0" -> "0.0"
  return s;
}

std::string NumberFormat::percent(double fraction, int decimals) {
  if (!std::isfinite(fraction)) return "-";
  return fixed(fraction * 100, decimals) + "%";
}

std::string NumberFormat::thousands(int64_t v) {
  std::string d = std::to_string(v < 0 ? -v : v), out;
  for (size_t i = 0; i < d.size(); ++i) {
    if (i > 0 && (d.size() - i) % 3 == 0) out += ',';
    out += d[i];
  }
  return v < 0 ? "-" + out : out;
}

std::string NumberFormat::bytes(uint64_t b) {
  const double v = double(b);
  if (v >= 1e9) return fixed(v / 1e9, 2) + " GB";
  if (v >= 1e6) return fixed(v / 1e6, 1) + " MB";
  if (v >= 1e3) return fixed(v / 1e3, 0) + " kB";
  return std::to_string(b) + " B";
}

std::string NumberFormat::seconds(double s) {
  if (!std::isfinite(s) || s < 0) return "-";
  if (s < 120) return fixed(s, 1) + " s";
  const int64_t t = int64_t(std::lround(s));
  char buf[48];
  if (t < 3600)
    std::snprintf(buf, sizeof buf, "%lld min %02lld s", (long long)(t / 60), (long long)(t % 60));
  else
    std::snprintf(buf, sizeof buf, "%lld h %02lld min", (long long)(t / 3600), (long long)(t % 3600 / 60));
  return buf;
}

std::string NumberFormat::fraction(double f) { return fixed(f, 2); }

std::string NumberFormat::amount(double chips, double pot) const {
  switch (units) {
    case Units::kChips:
      return fixed(chips, std::fabs(chips - std::round(chips)) < 1e-9 ? 0 : 1);
    case Units::kPotPercent:
      return pot > 0 ? fixed(chips / pot * 100, 0) + "%" : "-";
    case Units::kBigBlinds:
      return big_blind > 0 ? fixed(chips / big_blind, 1) + " bb" : "-";
  }
  return "-";
}

std::string NumberFormat::ev(double chips, double pot) const {
  switch (units) {
    case Units::kChips:
      return fixed(chips, 2);
    case Units::kPotPercent:
      return pot > 0 ? fixed(chips / pot * 100, 1) + "%" : "-";
    case Units::kBigBlinds:
      return big_blind > 0 ? fixed(chips / big_blind, 1) + " bb" : "-";
  }
  return "-";
}

std::string NumberFormat::ev_se(double chips, double pot) const {
  if (!std::isfinite(chips)) return "±?";
  switch (units) {
    case Units::kChips:
      return "±" + fixed(chips, 2);
    case Units::kPotPercent:
      return pot > 0 ? "±" + fixed(chips / pot * 100, 2) + "%" : "-";
    case Units::kBigBlinds:
      return big_blind > 0 ? "±" + fixed(chips / big_blind, 2) + " bb" : "-";
  }
  return "-";
}

bool NumberFormat::ev_uncertain(std::optional<double> se) const {
  if (!se) return false;
  return !std::isfinite(*se) || *se > kEvUncertainBb * (big_blind > 0 ? big_blind : 1);
}

std::string NumberFormat::ev_pm(double chips, std::optional<double> se, double pot) const {
  if (!se) return ev(chips, pot);
  return (ev_uncertain(se) ? "~" : "") + ev(chips, pot) + " " + ev_se(*se, pot);
}

double spot_big_blind(const std::string& spot_json, double fallback) {
  const auto doc = nlohmann::json::parse(spot_json, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return fallback;
  const nlohmann::json* spot = &doc;
  if (const auto it = doc.find("spot"); it != doc.end() && it->is_object()) spot = &*it;  // gs.spotdoc/2
  const auto game = spot->find("game");
  if (game == spot->end() || !game->is_object()) return fallback;
  const auto bb = game->find("bb");
  if (bb == game->end() || !bb->is_number()) return fallback;
  const double v = bb->get<double>();
  return std::isfinite(v) && v > 0 ? v : fallback;
}

}  // namespace gs::app
