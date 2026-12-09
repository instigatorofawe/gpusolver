#include "app/node_path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <functional>

#include "app/cards.hpp"

namespace gs::app {

namespace {

bool all_digits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// A non-negative integer without a leading zero (except "0"), at most 15 digits.
std::optional<int64_t> parse_amount(std::string_view s) {
  if (!all_digits(s) || s.size() > 15 || (s.size() > 1 && s[0] == '0')) return std::nullopt;
  int64_t v = 0;
  for (char c : s) v = v * 10 + (c - '0');
  return v;
}

int rank_of(char c) {
  static constexpr std::string_view kRanks = "23456789TJQKA";
  const size_t i = kRanks.find(c);
  return i == std::string_view::npos ? -1 : int(i);
}
int suit_of(char c) {
  static constexpr std::string_view kSuits = "cdhs";
  const size_t i = kSuits.find(c);
  return i == std::string_view::npos ? -1 : int(i);
}

// "8d", "QsJh2h": canonical card text (upper-case rank, lower-case suit), no repeats.
std::optional<std::vector<int>> parse_cards(std::string_view s) {
  if (s.empty() || s.size() % 2 != 0) return std::nullopt;
  std::vector<int> out;
  CardMask seen = 0;
  for (size_t i = 0; i < s.size(); i += 2) {
    const int r = rank_of(s[i]), u = suit_of(s[i + 1]);
    if (r < 0 || u < 0) return std::nullopt;
    const int c = make_card(r, u);
    if (seen & (CardMask{1} << c)) return std::nullopt;
    seen |= CardMask{1} << c;
    out.push_back(c);
  }
  return out;
}

std::optional<PathStep> parse_step(std::string_view raw) {
  if (raw.empty()) return std::nullopt;
  PathStep st;
  if (raw[0] == 'D') {
    auto cards = parse_cards(raw.substr(1));
    if (!cards) return std::nullopt;
    st.kind = PathStep::Kind::kDeal;
    st.cards = std::move(*cards);
    return st;
  }
  std::string_view body = raw;
  if (const size_t colon = raw.find(':'); colon != std::string_view::npos) {
    const std::string_view seat = raw.substr(0, colon);
    if (seat.empty() || !std::isalpha(static_cast<unsigned char>(seat[0]))) return std::nullopt;
    for (char c : seat)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '+') return std::nullopt;
    st.seat = std::string(seat);
    body = raw.substr(colon + 1);
  }
  if (body.empty()) return std::nullopt;
  const char k = body[0];
  const std::string_view rest = body.substr(1);
  switch (k) {
    case 'F':
    case 'X':
    case 'C':
      if (!rest.empty()) return std::nullopt;
      st.act = k;
      return st;
    case 'B':
    case 'R':
    case 'A': {
      const auto n = parse_amount(rest);
      if (!n) return std::nullopt;
      st.act = k;
      st.chips = *n;
      return st;
    }
    default:
      return std::nullopt;
  }
}

// HU postflop betting state: street commitments since the spot root.
struct Betting {
  int actor = 0;
  std::array<int64_t, 2> street_start{0, 0};  // cumulative commitment at the start of the street
  std::array<int64_t, 2> street_to{0, 0};     // street bet-to
  bool facing() const { return street_to[size_t(1 - actor)] > street_to[size_t(actor)]; }
  void apply(char act, int64_t chips) {
    if (act == 'C')
      street_to[size_t(actor)] = street_to[size_t(1 - actor)];
    else if (act == 'B' || act == 'R' || act == 'A')
      street_to[size_t(actor)] = chips;
    actor = 1 - actor;
  }
  void deal() {
    for (size_t s = 0; s < 2; ++s) street_start[s] += street_to[s];
    street_to = {0, 0};
    actor = 0;
  }
};

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

}  // namespace

std::optional<std::vector<PathStep>> parse_path(std::string_view path) {
  std::vector<PathStep> out;
  if (path == "-") return out;
  if (path.empty()) return std::nullopt;
  for (;;) {
    const size_t slash = path.find('/');
    auto st = parse_step(path.substr(0, slash));
    if (!st) return std::nullopt;
    out.push_back(std::move(*st));
    if (slash == std::string_view::npos) break;
    path.remove_prefix(slash + 1);
  }
  return out;
}

bool is_valid_path(std::string_view path) { return parse_path(path).has_value(); }

std::string format_step(const PathStep& s) {
  if (s.kind == PathStep::Kind::kDeal) {
    std::string out = "D";
    for (int c : s.cards) out += card_name(c);
    return out;
  }
  std::string out = s.seat.empty() ? std::string() : s.seat + ":";
  out += s.act;
  if (s.act == 'B' || s.act == 'R' || s.act == 'A') out += std::to_string(s.chips);
  return out;
}

std::string format_path(const std::vector<PathStep>& steps) {
  if (steps.empty()) return "-";
  std::string out;
  for (size_t i = 0; i < steps.size(); ++i) {
    if (i) out += '/';
    out += format_step(steps[i]);
  }
  return out;
}

std::vector<int> dealt_cards(std::string_view path) {
  std::vector<int> out;
  if (const auto steps = parse_path(path))
    for (const auto& s : *steps)
      if (s.kind == PathStep::Kind::kDeal) out.insert(out.end(), s.cards.begin(), s.cards.end());
  return out;
}

int path_depth(std::string_view path) {
  const auto steps = parse_path(path);
  return steps ? int(steps->size()) : -1;
}

bool has_pio_ids(std::string_view path, gs::api::Street street, size_t seats) {
  if (seats != 2 || street == gs::api::Street::kPreflop) return false;
  return !pio_node_id(path).empty() || path == "-";
}

std::string pio_node_id(std::string_view path) {
  const auto steps = parse_path(path);
  if (!steps) return {};
  for (const auto& s : *steps)  // a flop dealt inside the path: a preflop-rooted tree (no Pio form)
    if (s.kind == PathStep::Kind::kDeal && s.cards.size() >= 3) return {};
  Betting b;
  std::string out = "r:0";
  for (const auto& s : *steps) {
    if (s.kind == PathStep::Kind::kDeal) {
      out += ':';
      for (int c : s.cards) out += card_name(c);
      b.deal();
      continue;
    }
    switch (s.act) {
      case 'F':
        out += ":f";
        break;
      case 'X':
      case 'C':
        out += ":c";
        break;
      default:
        out += ":b" + std::to_string(b.street_start[size_t(b.actor)] + s.chips);
        break;
    }
    b.apply(s.act, s.chips);
  }
  return out;
}

std::optional<std::string> path_from_pio(std::string_view pio, const std::vector<int64_t>* stacks) {
  std::vector<std::string_view> tokens;
  for (;;) {
    const size_t colon = pio.find(':');
    tokens.push_back(pio.substr(0, colon));
    if (colon == std::string_view::npos) break;
    pio.remove_prefix(colon + 1);
  }
  if (tokens.size() >= 2 && tokens[0] == "r" && tokens[1] == "0")
    tokens.erase(tokens.begin(), tokens.begin() + 2);
  else if (tokens.size() == 1 && tokens[0] == "r")
    return std::nullopt;
  if (tokens.size() == 1 && tokens[0].empty()) return std::nullopt;  // "" alone
  std::optional<int64_t> effective;
  if (stacks && stacks->size() >= 2) effective = *std::min_element(stacks->begin(), stacks->end());
  Betting b;
  std::vector<PathStep> steps;
  for (const std::string_view t : tokens) {
    if (t.empty()) return std::nullopt;
    PathStep st;
    if (t == "f") {
      st.act = 'F';
    } else if (t == "c") {
      st.act = b.facing() ? 'C' : 'X';
    } else if (t[0] == 'b') {
      const auto total = parse_amount(t.substr(1));
      if (!total) return std::nullopt;
      const int64_t street = *total - b.street_start[size_t(b.actor)];
      if (street <= std::max(b.street_to[0], b.street_to[1])) return std::nullopt;
      st.act = effective && *total == *effective ? 'A' : b.facing() ? 'R' : 'B';
      st.chips = street;
    } else if (auto cards = parse_cards(t)) {
      st.kind = PathStep::Kind::kDeal;
      st.cards = std::move(*cards);
      steps.push_back(std::move(st));
      b.deal();
      continue;
    } else {
      return std::nullopt;
    }
    b.apply(st.act, st.chips);
    steps.push_back(std::move(st));
  }
  return format_path(steps);
}

std::optional<std::string> parse_node_input(std::string_view text, const std::vector<int64_t>* stacks) {
  const std::string_view t = trim(text);
  if (t.empty()) return std::nullopt;
  if (is_valid_path(t)) {
    // UA1: a typed flop ("D2c3c4c") is written in the engine's canonical order (descending card index), as the
    // flop picker writes it, so the requested path is the answered one; the user's suits are kept.
    std::string out(t);
    size_t pos = 0;
    while (pos <= out.size()) {
      const size_t end = std::min(out.find('/', pos), out.size());
      if (end - pos == 7 && out[pos] == 'D') {
        std::array<int, 3> c{};
        bool ok = true;
        for (size_t k = 0; k < 3 && ok; ++k) {
          const auto card = parse_card(std::string_view(out).substr(pos + 1 + 2 * k, 2));
          ok = card.has_value();
          if (ok) c[k] = *card;
        }
        if (ok) {
          std::sort(c.begin(), c.end(), std::greater<int>());
          out.replace(pos + 1, 6, card_name(c[0]) + card_name(c[1]) + card_name(c[2]));
        }
      }
      pos = end + 1;
    }
    return out;
  }
  return path_from_pio(t, stacks);
}

std::string display_node_id(std::string_view path, NodeIdForm form, bool pio_ids) {
  if (form == NodeIdForm::kCanonical || !pio_ids) return std::string(path);
  std::string pio = pio_node_id(path);
  return pio.empty() ? std::string(path) : pio;
}

}  // namespace gs::app
