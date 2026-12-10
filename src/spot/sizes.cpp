// Size expressions: PioSOLVER syntax and the engine syntax (spot.hpp, docs/design/spot_adapter.md §3).
#include <cctype>
#include <charconv>
#include <cmath>
#include <stdexcept>

#include "spot/spot.hpp"

namespace gs::spot {

namespace {

// Non-negative decimal: digits with at most one '.', at least one digit.
std::optional<double> decimal(std::string_view s) {
  int digits = 0, dots = 0;
  for (char c : s) {
    if (c >= '0' && c <= '9')
      ++digits;
    else if (c == '.')
      ++dots;
    else
      return std::nullopt;
  }
  if (digits == 0 || dots > 1 || s.size() > 24) return std::nullopt;
  return std::strtod(std::string(s).c_str(), nullptr);
}

std::optional<int> integer(std::string_view s) {
  if (s.empty() || s.size() > 6) return std::nullopt;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + (c - '0');
  }
  return v;
}

// Numbers in a size must be below this, so that their plain-decimal text (num_text) stays within the
// grammar's 24-character limit and normalization is a fixed point (schemas/README.md §4).
constexpr double kMaxSizeNumber = 1e15;

// Shortest round-trip text of a number in plain decimal ("33", "2.5", "0.1", "0.00001"; never an exponent,
// which the size grammar does not accept).
std::string num_text(double v) {
  if (v == std::floor(v) && std::fabs(v) < 1e15) return std::to_string(int64_t(v));
  char buf[400];
  const auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed);
  return std::string(buf, r.ptr);
}

std::string parse_one_raw(std::string_view s, bool for_raise, bool pio, SizeExpr& out);

// Parses one element (lower case, no whitespace). Returns an error message, empty when ok.
std::string parse_one(std::string_view s, bool for_raise, bool pio, SizeExpr& out) {
  std::string why = parse_one_raw(s, for_raise, pio, out);
  if (why.empty() && !(out.num < kMaxSizeNumber)) why = "number too large (must be below 1000000000000000)";
  return why;
}

std::string parse_one_raw(std::string_view s, bool for_raise, bool pio, SizeExpr& out) {
  using K = BetSize::Kind;
  if (s == "a") {
    out = {K::kAllIn, 0, 0, {}};
    return {};
  }
  if (s == "e") {
    out = {K::kGeometric, 0, 0, {}};
    return {};
  }
  // PL3 aliases (plo.md §5.2), both limits: "pot" = 100% (normalized to "100%"), "max" = the largest legal
  // amount, which is what "a" means (normalized as "max").
  if (s == "pot") {
    out = {K::kPotRelative, 100, 0, {}};
    return {};
  }
  if (s == "max") {
    out = {K::kAllIn, 0, 0, {}};
    out.max = true;
    return {};
  }
  const char last = s.back();
  const std::string_view head = s.substr(0, s.size() - 1);
  if (pio && decimal(s)) {
    const double v = *decimal(s);
    if (!(v > 0)) return "pot percentage must be a positive number";
    out = {K::kPotRelative, v, 0, {}};
    return {};
  }
  if (last == '%') {
    const auto e = head.find('e');
    if (e != std::string_view::npos) {  // [N]eM%
      int streets = 0;
      if (e > 0) {
        auto n = integer(head.substr(0, e));
        if (!n || *n < 1) return "geometric street count must be a positive integer";
        streets = *n;
      }
      auto m = decimal(head.substr(e + 1));
      if (!m || !(*m > 0)) return "geometric maximum must be a positive percentage";
      out = {K::kGeometric, *m, streets, {}};
      return {};
    }
    auto v = decimal(head);
    if (!v || !(*v > 0)) return "pot percentage must be a positive number";
    out = {K::kPotRelative, *v, 0, {}};
    return {};
  }
  if (last == 'x') {
    if (!for_raise) return "'x' (multiple of the bet faced) is only valid for raises";
    auto v = decimal(head);
    if (!v) return "raise multiple must be a number, e.g. 3x";
    if (pio && *v < 2) return "raise multiple below 2x (2x is the minimum legal raise)";
    if (!(*v > 1)) return "raise multiple must be greater than 1";
    out = {K::kPrevBetRelative, *v, 0, {}};
    return {};
  }
  if (last == 'e') {
    auto n = integer(head);
    if (!n || *n < 1) return "geometric street count must be a positive integer";
    out = {K::kGeometric, 0, *n, {}};
    return {};
  }
  if (last == 'c') {
    // Pio: any positive chip amount (a multiple of the chip unit, checked when compiled); engine: integer.
    auto v =
        pio ? decimal(head) : (integer(head) ? std::optional<double>(double(*integer(head))) : std::nullopt);
    if (!v || !(*v > 0)) return "chip amount must be a positive number, e.g. 20c";
    out = {K::kConstant, *v, 0, {}};
    return {};
  }
  if (last == 'r') {
    if (!for_raise) return "raise cap 'r' is only valid for raises";
    const auto c = head.find('c');
    if (c == std::string_view::npos) return "raise cap must follow a chip amount, e.g. 20c3r";
    auto v = decimal(head.substr(0, c));
    auto cap = integer(head.substr(c + 1));
    if (!v || !(*v > 0)) return "chip amount must be a positive number";
    if (!cap || *cap < 1) return "raise cap must be a positive integer";
    out = {K::kConstant, *v, *cap, {}};
    return {};
  }
  return pio ? "expected a number (% pot), Nc, Nx, e, Ne, a, pot or max"
             : "must end in one of %, x, c, r, e, a (or be pot or max)";
}

}  // namespace

SizeList parse_size_list(std::string_view text, bool for_raise, bool pio) {
  SizeList r;
  size_t p = 0;
  bool all_blank = true;
  for (char c : text)
    if (!std::isspace(static_cast<unsigned char>(c))) all_blank = false;
  if (all_blank) return r;
  while (p <= text.size()) {
    size_t q = text.find(',', p);
    if (q == std::string_view::npos) q = text.size();
    const std::string_view raw = text.substr(p, q - p);
    size_t a = 0;
    while (a < raw.size() && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
    size_t b = raw.size();
    while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
    std::string el;
    for (char c : raw)
      if (!std::isspace(static_cast<unsigned char>(c)))
        el += char(std::tolower(static_cast<unsigned char>(c)));
    if (el.empty()) {
      r.error = "empty element in the size list";
      r.error_pos = int32_t(p + a);
      r.items.clear();
      return r;
    }
    SizeExpr e;
    const std::string why = parse_one(el, for_raise, pio, e);
    if (!why.empty()) {
      r.error = "size \"" + std::string(raw.substr(a)) + "\": " + why;
      r.error_pos = int32_t(p + a);
      r.items.clear();
      return r;
    }
    e.text = std::string(raw.substr(a, b - a));
    r.items.push_back(std::move(e));
    p = q + 1;
  }
  return r;
}

std::string engine_text(const std::vector<SizeExpr>& items) {
  using K = BetSize::Kind;
  std::string s;
  for (const SizeExpr& e : items) {
    if (!s.empty()) s += ", ";
    switch (e.kind) {
      case K::kPotRelative:
        s += num_text(e.num) + "%";
        break;
      case K::kPrevBetRelative:
        s += num_text(e.num) + "x";
        break;
      case K::kConstant:
        s += num_text(e.num) + "c";
        if (e.count) s += std::to_string(e.count) + "r";
        break;
      case K::kGeometric:
        if (e.count) s += std::to_string(e.count);
        s += "e";
        if (e.num > 0) s += num_text(e.num) + "%";
        break;
      case K::kAllIn:
        s += e.max ? "max" : "a";
        break;
    }
  }
  return s;
}

std::string pio_text(const std::vector<SizeExpr>& items, std::vector<std::string>* dropped) {
  using K = BetSize::Kind;
  std::string s;
  for (const SizeExpr& e : items) {
    std::string t;
    switch (e.kind) {
      case K::kPotRelative:
        t = num_text(e.num);
        break;
      case K::kPrevBetRelative:
        if (e.num >= 2) t = num_text(e.num) + "x";
        break;
      case K::kConstant:
        if (!e.count) t = num_text(e.num) + "c";
        break;
      case K::kGeometric:
        if (e.num <= 0) t = (e.count ? std::to_string(e.count) : "") + "e";
        break;
      case K::kAllIn:
        t = "a";
        break;
    }
    if (t.empty()) {
      if (dropped) dropped->push_back(engine_text({e}));
      continue;
    }
    if (!s.empty()) s += ", ";
    s += t;
  }
  return s;
}

std::vector<BetSize> to_bet_sizes(const std::vector<SizeExpr>& items, double chip_unit) {
  using K = BetSize::Kind;
  std::vector<BetSize> out;
  for (const SizeExpr& e : items) {
    BetSize bs;
    switch (e.kind) {
      case K::kPotRelative:
        bs = BetSize::pot(e.num / 100.0);
        break;
      case K::kPrevBetRelative:
        bs = BetSize::prev(e.num);
        break;
      case K::kConstant: {
        const double chips = e.num / chip_unit;
        const double r = std::round(chips);
        if (std::fabs(chips - r) > 1e-9 * std::max(1.0, r) || r < 1 || r > double(1 << 30))
          throw std::invalid_argument("chip amount " + num_text(e.num) +
                                      "c is not a whole number of chip units (" + num_text(chip_unit) + ")");
        bs = BetSize::constant(int(r), e.count);
        break;
      }
      case K::kGeometric:
        bs = e.num > 0 ? BetSize::geometric(e.count, e.num / 100.0) : BetSize::geometric(e.count);
        break;
      case K::kAllIn:
        bs = BetSize::all_in();
        break;
    }
    bs.text = e.text;
    out.push_back(std::move(bs));
  }
  return out;
}

}  // namespace gs::spot
