// MC11: path translation between a blueprint and the exact solve of its 2-way or 3-way projection, and the suit map
// between two suit-isomorphic 2-seat or 3-seat postflop spots (poker.hpp; gui_contracts.md §4.16; unified_app.md §3.5).
//
// A blueprint path is "<prefix>/D<flop>/<suffix>" (node_paths.md §8); the projection's root is the flop decision,
// so its paths are "<suffix>" ("-" at the root). The postflop trees are the same node for node (the projection
// compiles the blueprint's own template, mc10.md §6), so actions translate as they are; dealt cards go through
// the suit map (blueprint suit -> projected suit).
#include <algorithm>
#include <array>
#include <bit>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "spot/spot_key.hpp"

namespace gs::api {

namespace {

using nlohmann::json;

std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> steps;
  if (path.empty() || path == "-") return steps;
  size_t pos = 0;
  for (;;) {
    const size_t end = path.find('/', pos);
    steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return steps;
}
// A step without its optional "seat:" prefix (node_paths.md §1: readers accept it, writers never emit it).
std::string bare(const std::string& step) {
  const size_t c = step.find(':');
  return c == std::string::npos ? step : step.substr(c + 1);
}
bool is_deal(const std::string& step) { return !step.empty() && step[0] == 'D'; }

using Perm = std::array<uint8_t, 4>;

bool valid_perm(const Perm& p) {
  std::array<bool, 4> seen{};
  for (uint8_t s : p) {
    if (s > 3 || seen[s]) return false;
    seen[s] = true;
  }
  return true;
}
Perm inverse(const Perm& p) {
  Perm q{};
  for (uint8_t s = 0; s < 4; ++s) q[p[s]] = s;
  return q;
}
Card map_card(Card c, const Perm& p) { return make_card(rank_of(c), p[size_t(suit_of(c))]); }
CardMask map_mask(const std::vector<Card>& cards, const Perm& p) {
  CardMask m = 0;
  for (Card c : cards) m |= card_bit(map_card(c, p));
  return m;
}
std::string board_string(std::vector<Card> b) {
  std::sort(b.begin(), b.end(), std::greater<Card>());
  std::string s;
  for (Card c : b) s += card_string(c);
  return s;
}

// The parts of a derived_from object that translation needs.
struct Link {
  std::vector<std::string> prefix;  // preflop steps of the flop root, bare
  std::string prefix_text;          // as written ("-" for none)
  std::vector<Card> board;          // the blueprint's flop
  Perm map{0, 1, 2, 3};             // blueprint suit -> projected suit
};

std::optional<Link> parse_link(const std::string& derived_from_json, const U8Vec& suit_map, Status& st) {
  json df;
  try {
    df = json::parse(derived_from_json);
  } catch (const std::exception&) {
    st = {Code::kInvalidArgument, "derived_from is not JSON", ""};
    return std::nullopt;
  }
  if (!df.is_object() || !df.contains("path") || !df["path"].is_string()) {
    st = {Code::kInvalidArgument, "derived_from has no path", "/path"};
    return std::nullopt;
  }
  Link l;
  const std::vector<std::string> steps = split_path(df["path"].get<std::string>());
  size_t d = steps.size();
  for (size_t i = 0; i < steps.size(); ++i)
    if (is_deal(steps[i])) {
      d = i;
      break;
    }
  const auto flop = d + 1 == steps.size() ? parse_cards(std::string_view(steps[d]).substr(1)) : std::nullopt;
  if (!flop || flop->size() != 3 || std::popcount(mask_of(*flop)) != 3) {
    st = {Code::kInvalidArgument, "derived_from.path is not a flop decision <prefix>/D<flop>", "/path"};
    return std::nullopt;
  }
  l.board = *flop;
  for (size_t i = 0; i < d; ++i) {
    l.prefix.push_back(bare(steps[i]));
    l.prefix_text += (i ? "/" : "") + steps[i];
  }
  if (l.prefix_text.empty()) l.prefix_text = "-";
  if (!suit_map.empty()) {
    if (suit_map.size() != 4) {
      st = {Code::kInvalidArgument, "a suit map has 4 entries", ""};
      return std::nullopt;
    }
    std::copy(suit_map.begin(), suit_map.end(), l.map.begin());
  } else if (df.contains("translation") && df["translation"].is_object() &&
             df["translation"].contains("suit_map")) {
    const json& m = df["translation"]["suit_map"];
    if (!m.is_array() || m.size() != 4) {
      st = {Code::kInvalidArgument, "derived_from.translation.suit_map has 4 entries", "/translation/suit_map"};
      return std::nullopt;
    }
    for (size_t s = 0; s < 4; ++s) {
      if (!m[s].is_number_integer()) {
        st = {Code::kInvalidArgument, "derived_from.translation.suit_map holds suits 0-3", "/translation/suit_map"};
        return std::nullopt;
      }
      const int v = m[s].get<int>();
      l.map[s] = uint8_t(v < 0 || v > 3 ? 255 : v);
    }
  }
  if (!valid_perm(l.map)) {
    st = {Code::kInvalidArgument, "the suit map is not a permutation of the four suits", ""};
    return std::nullopt;
  }
  return l;
}

// Maps the D steps of `steps` [from, end) through `p`; action steps lose their seat prefix. nullopt (st set) for a
// malformed deal.
std::optional<std::string> map_steps(const std::vector<std::string>& steps, size_t from, const Perm& p, Status& st) {
  std::string out;
  for (size_t i = from; i < steps.size(); ++i) {
    std::string s = bare(steps[i]);
    if (s.empty()) {
      st = {Code::kInvalidArgument, "empty path step", steps[i]};
      return std::nullopt;
    }
    if (is_deal(s)) {
      const auto cards = parse_cards(std::string_view(s).substr(1));
      if (!cards || cards->empty()) {
        st = {Code::kInvalidArgument, "malformed step", steps[i]};
        return std::nullopt;
      }
      s = "D";
      for (Card c : *cards) s += card_string(map_card(c, p));
    }
    out += (out.empty() ? "" : "/") + s;
  }
  return out.empty() ? std::string("-") : out;
}

}  // namespace

PathTranslation to_projected_path(const std::string& derived_from_json, const std::string& blueprint_path,
                                  const U8Vec& suit_map) noexcept {
  PathTranslation r;
  try {
    const std::optional<Link> l = parse_link(derived_from_json, suit_map, r.status);
    if (!l) return r;
    const std::vector<std::string> steps = split_path(blueprint_path);
    size_t d = steps.size();
    for (size_t i = 0; i < steps.size(); ++i)
      if (is_deal(bare(steps[i]))) {
        d = i;
        break;
      }
    bool same_line = d == l->prefix.size();
    for (size_t i = 0; same_line && i < d; ++i) same_line = bare(steps[i]) == l->prefix[i];
    if (!same_line) {
      r.status = {Code::kNotFound, "another preflop line than the projection's (" + l->prefix_text + ")", blueprint_path};
      return r;
    }
    if (d == steps.size()) {
      r.status = {Code::kNotFound, "above the flop decision: the projection starts at " + l->prefix_text + "/D<flop>",
                  blueprint_path};
      return r;
    }
    const auto flop = parse_cards(std::string_view(bare(steps[d])).substr(1));
    if (!flop || flop->size() != 3 || std::popcount(mask_of(*flop)) != 3) {
      r.status = {Code::kInvalidArgument, "the flop step deals three distinct cards", steps[d]};
      return r;
    }
    // The flop on the path carried onto the projection's: as given (an explicit map, or the projection's own flop),
    // else through a suit permutation onto the projection's flop (an isomorphic flop of the same line).
    Perm p = l->map;
    const CardMask target = map_mask(l->board, l->map);
    if (map_mask(*flop, p) != target) {
      if (!suit_map.empty()) {
        r.status = {Code::kInvalidArgument, "the suit map does not carry flop " + board_string(*flop) +
                                                " onto the projection's board " +
                                                board_string(std::vector<Card>{map_card(l->board[0], l->map),
                                                                               map_card(l->board[1], l->map),
                                                                               map_card(l->board[2], l->map)}),
                    steps[d]};
        return r;
      }
      Perm pi{0, 1, 2, 3};
      bool found = false;
      do {
        if (map_mask(*flop, pi) == mask_of(l->board)) {
          found = true;
          break;
        }
      } while (std::next_permutation(pi.begin(), pi.end()));
      if (!found) {
        r.status = {Code::kNotFound, "another flop: " + board_string(*flop) + " is not " + board_string(l->board) +
                                         " up to suits",
                    steps[d]};
        return r;
      }
      for (size_t s = 0; s < 4; ++s) p[s] = l->map[pi[s]];
    }
    const std::optional<std::string> out = map_steps(steps, d + 1, p, r.status);
    if (!out) return r;
    r.path = *out;
  } catch (const std::bad_alloc&) {
    r = {};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    r = {};
    r.status = {Code::kInternal, e.what(), ""};
  }
  return r;
}

PathTranslation to_blueprint_path(const std::string& derived_from_json, const std::string& projected_path,
                                  const U8Vec& suit_map) noexcept {
  PathTranslation r;
  try {
    const std::optional<Link> l = parse_link(derived_from_json, suit_map, r.status);
    if (!l) return r;
    const std::vector<std::string> steps = split_path(projected_path);
    for (const std::string& s : steps)
      if (s.empty()) {
        r.status = {Code::kInvalidArgument, "empty path step", projected_path};
        return r;
      }
    const std::optional<std::string> tail = map_steps(steps, 0, inverse(l->map), r.status);
    if (!tail) return r;
    const std::string root = (l->prefix_text == "-" ? std::string() : l->prefix_text + "/") + "D" + board_string(l->board);
    r.path = *tail == "-" ? root : root + "/" + *tail;
  } catch (const std::bad_alloc&) {
    r = {};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    r = {};
    r.status = {Code::kInternal, e.what(), ""};
  }
  return r;
}

SuitMap spot_suit_map(const std::string& from_spot_json, const std::string& to_spot_json) noexcept {
  SuitMap r;
  try {
    const spot::SpotKeyResult a = spot::spot_key(from_spot_json);
    if (!a.status.ok()) {
      r.status = {Code::kInvalidArgument, "first spot: " + a.status.message, a.status.location};
      return r;
    }
    const spot::SpotKeyResult b = spot::spot_key(to_spot_json);
    if (!b.status.ok()) {
      r.status = {Code::kInvalidArgument, "second spot: " + b.status.message, b.status.location};
      return r;
    }
    if (a.spot_key != b.spot_key) {
      r.status = {Code::kInvalidArgument, "the spots differ (keys " + a.spot_key + ", " + b.spot_key + ")", ""};
      return r;
    }
    const Perm ib = inverse(b.suit_perm);
    r.map.resize(4);
    for (size_t s = 0; s < 4; ++s) r.map[s] = ib[a.suit_perm[s]];
  } catch (const std::bad_alloc&) {
    r = {};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    r = {};
    r.status = {Code::kInternal, e.what(), ""};
  }
  return r;
}

}  // namespace gs::api
