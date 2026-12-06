#include "gpusolver/tree_config.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <stdexcept>

namespace gs {

const char* street_name(Street s) {
  switch (s) {
    case Street::kFlop:
      return "flop";
    case Street::kTurn:
      return "turn";
    case Street::kRiver:
      return "river";
  }
  return "?";
}

namespace {

[[noreturn]] void fail(std::string_view elem, const std::string& why) {
  throw std::invalid_argument("bet size \"" + std::string(elem) + "\": " + why);
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

// Non-negative decimal: digits with at most one '.', at least one digit.
std::optional<double> parse_decimal(std::string_view s) {
  int digits = 0, dots = 0;
  for (char c : s) {
    if (c >= '0' && c <= '9')
      ++digits;
    else if (c == '.')
      ++dots;
    else
      return std::nullopt;
  }
  if (digits == 0 || dots > 1) return std::nullopt;
  return std::strtod(std::string(s).c_str(), nullptr);
}

std::optional<int> parse_int(std::string_view s) {
  if (s.empty() || s.size() > 9) return std::nullopt;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + (c - '0');
  }
  return v;
}

BetSize parse_one(std::string_view elem, bool for_raise) {
  std::string lower(elem);
  for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
  const std::string_view s = lower;
  const char last = s.back();
  const std::string_view head = s.substr(0, s.size() - 1);

  if (s == "a") return BetSize::all_in();
  if (s == "e") return BetSize::geometric();

  if (last == '%') {
    // "N%" or geometric with cap "[N]eM%".
    const auto e = head.find('e');
    if (e != std::string_view::npos) {
      int streets = 0;
      if (e > 0) {
        auto n = parse_int(head.substr(0, e));
        if (!n || *n < 1) fail(elem, "geometric street count must be a positive integer");
        streets = *n;
      }
      auto m = parse_decimal(head.substr(e + 1));
      if (!m || *m <= 0) fail(elem, "geometric maximum must be a positive percentage");
      return BetSize::geometric(streets, *m / 100.0);
    }
    auto v = parse_decimal(head);
    if (!v || *v <= 0) fail(elem, "pot percentage must be a positive number");
    return BetSize::pot(*v / 100.0);
  }
  if (last == 'x') {
    if (!for_raise) fail(elem, "'x' (previous-bet multiple) is only valid for raises");
    auto v = parse_decimal(head);
    if (!v || *v <= 1.0) fail(elem, "raise multiple must be a number greater than 1");
    return BetSize::prev(*v);
  }
  if (last == 'e') {
    auto n = parse_int(head);
    if (!n || *n < 1) fail(elem, "geometric street count must be a positive integer");
    return BetSize::geometric(*n);
  }
  if (last == 'c') {
    auto v = parse_int(head);
    if (!v || *v < 1) fail(elem, "constant size must be a positive integer number of chips");
    return BetSize::constant(*v);
  }
  if (last == 'r') {
    if (!for_raise) fail(elem, "raise cap 'r' is only valid for raises");
    const auto c = head.find('c');
    if (c == std::string_view::npos) fail(elem, "raise cap must follow a constant size, e.g. \"20c3r\"");
    auto v = parse_int(head.substr(0, c));
    auto cap = parse_int(head.substr(c + 1));
    if (!v || *v < 1) fail(elem, "constant size must be a positive integer number of chips");
    if (!cap || *cap < 1) fail(elem, "raise cap must be a positive integer");
    return BetSize::constant(*v, *cap);
  }
  fail(elem, "must end in one of %, x, c, r, e, a");
}

}  // namespace

std::vector<BetSize> parse_bet_sizes(std::string_view s, bool for_raise) {
  std::vector<BetSize> out;
  if (trim(s).empty()) return out;
  size_t pos = 0;
  while (true) {
    const size_t comma = s.find(',', pos);
    const std::string_view raw = s.substr(pos, comma == std::string_view::npos ? s.npos : comma - pos);
    const std::string_view elem = trim(raw);
    if (elem.empty()) throw std::invalid_argument("bet size list \"" + std::string(s) + "\": empty element");
    std::string compact;  // allow inner whitespace like "33 %"
    for (char c : elem)
      if (!std::isspace(static_cast<unsigned char>(c))) compact += c;
    out.push_back(parse_one(compact, for_raise));
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return out;
}

std::string to_string(const BetSize& b) {
  std::ostringstream os;
  switch (b.kind) {
    case BetSize::Kind::kPotRelative:
      os << b.value * 100 << "%";
      break;
    case BetSize::Kind::kPrevBetRelative:
      os << b.value << "x";
      break;
    case BetSize::Kind::kConstant:
      os << int(b.value) << "c";
      if (b.count) os << b.count << "r";
      break;
    case BetSize::Kind::kGeometric:
      if (b.count) os << b.count;
      os << "e";
      if (std::isfinite(b.value)) os << b.value * 100 << "%";
      break;
    case BetSize::Kind::kAllIn:
      os << "a";
      break;
  }
  return os.str();
}

BetSizeOptions BetSizeOptions::parse(std::string_view bet, std::string_view raise) {
  return {parse_bet_sizes(bet, false), parse_bet_sizes(raise, true)};
}

void TreeConfig::validate() const {
  auto bad = [](const std::string& m) { throw std::invalid_argument("TreeConfig: " + m); };
  if (starting_pot <= 0) bad("starting_pot must be > 0");
  if (effective_stack <= 0) bad("effective_stack must be > 0");
  if (int64_t(starting_pot) + 2 * int64_t(effective_stack) > (int64_t{1} << 30))
    bad("pot + stacks too large");
  if (!(add_allin_threshold >= 0) || !std::isfinite(add_allin_threshold))
    bad("add_allin_threshold must be >= 0");
  if (!(force_allin_threshold >= 0) || !std::isfinite(force_allin_threshold))
    bad("force_allin_threshold must be >= 0");
  if (!(merging_threshold >= 0) || !std::isfinite(merging_threshold)) bad("merging_threshold must be >= 0");
  if (!(rake_rate >= 0 && rake_rate <= 1)) bad("rake_rate must be in [0, 1]");
  if (!(rake_cap >= 0)) bad("rake_cap must be >= 0 (infinity = no cap)");
  // The same per-kind ranges the parser enforces, for sizes built in code.
  auto check_list = [&](const std::vector<BetSize>& list, bool for_raise, const std::string& where) {
    for (const BetSize& b : list) {
      const std::string what = where + ": '" + to_string(b) + "' ";
      const bool raise_only =
          b.kind == BetSize::Kind::kPrevBetRelative || (b.kind == BetSize::Kind::kConstant && b.count);
      if (raise_only && !for_raise) bad(what + "is raise-only");
      switch (b.kind) {
        case BetSize::Kind::kPotRelative:
          if (!std::isfinite(b.value) || !(b.value > 0)) bad(what + "needs a finite pot fraction > 0");
          break;
        case BetSize::Kind::kPrevBetRelative:
          if (!std::isfinite(b.value) || !(b.value > 1)) bad(what + "needs a finite multiple > 1");
          break;
        case BetSize::Kind::kConstant:
          if (!(b.value >= 1) || b.value > double(1 << 30) || b.value != std::floor(b.value))
            bad(what + "needs a positive integer chip count");
          if (b.count < 0) bad(what + "needs a raise cap >= 0");
          break;
        case BetSize::Kind::kGeometric:
          if (std::isnan(b.value) || !(b.value > 0)) bad(what + "needs a maximum pot fraction > 0");
          if (b.count < 0) bad(what + "needs a street count >= 0");
          break;
        case BetSize::Kind::kAllIn:
          break;
      }
    }
  };
  for (int s = 0; s < kNumStreets; ++s) {
    if (max_raises[s] < -1) bad("max_raises must be >= -1");
    const std::string sn = street_name(Street(s));
    for (int p = 0; p < 2; ++p) {
      const std::string who = sn + " player " + std::to_string(p);
      check_list(sizes[s][p].bet, false, who + " bet sizes");
      check_list(sizes[s][p].raise, true, who + " raise sizes");
    }
    if (donk_sizes[s]) check_list(*donk_sizes[s], false, sn + " donk sizes");
  }
  // PioSOLVER options (E4b).
  if (pio.allin_threshold && !(*pio.allin_threshold >= 0 && *pio.allin_threshold <= 1))
    bad("pio.allin_threshold must be in [0, 1]");
  if (std::isnan(pio.add_allin_max_pot) || !(pio.add_allin_max_pot >= 0))
    bad("pio.add_allin_max_pot must be >= 0");
  if (pio.min_bet < 0 || pio.min_bet > effective_stack) bad("pio.min_bet must be in [0, effective_stack]");
  if (pio.force_flop != PioTreeOptions::ForceFlop::kNone && initial_street == Street::kFlop) {
    const bool oop_bet = pio.force_flop == PioTreeOptions::ForceFlop::kOopBet;
    if (sizes[0][oop_bet ? 0 : 1].bet.empty())
      bad(std::string("pio.force_flop: ") + (oop_bet ? "OOP" : "IP") + " has no flop bet sizes");
  }
  if (pio.after_raise) {
    check_list(pio.after_raise->bet, false, "pio.after_raise bet sizes");
    check_list(pio.after_raise->raise, true, "pio.after_raise raise sizes");
  }
}

}  // namespace gs
