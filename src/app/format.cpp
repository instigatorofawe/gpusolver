#include "app/format.hpp"

#include <cmath>
#include <cstdio>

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

}  // namespace gs::app
