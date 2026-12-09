#include "app/card_nav.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <random>

namespace gs::app {

namespace {

bool is_deal(std::string_view step) { return step.size() >= 3 && step[0] == 'D'; }

// One card per postflop deal step ("D8d"); a flop dealt inside a preflop-rooted tree is a 3-card step (UA1).
std::optional<int> deal_card(std::string_view step) {
  const auto c = deal_step_cards(step);
  if (!c) return std::nullopt;
  return c->back();
}

std::string deal_token(const std::vector<int>& cards) {
  std::string t = "D";
  for (const int c : cards) t += card_name(c);
  return t;
}

// The result of setting the cards of deal step `at` to `cards` in `steps` (the rest kept, cut at a later deal
// that holds one of them). `card` is the card reported as changed.
CardNavResult with_cards(std::vector<std::string> steps, size_t at, const std::vector<int>& cards, int card) {
  CardNavResult r;
  r.card = card;
  r.step = at;
  if (at == steps.size())
    steps.push_back(deal_token(cards));
  else
    steps[at] = deal_token(cards);
  size_t keep = steps.size();
  for (size_t j = at + 1; j < steps.size() && keep == steps.size(); ++j)
    if (const auto later = deal_step_cards(steps[j]))
      for (const int c : *later)
        if (std::find(cards.begin(), cards.end(), c) != cards.end()) {
          keep = j;
          r.truncated = true;
          r.note = card_name(c) + " is dealt later on this line; stopped at that chance node";
          break;
        }
  r.path = join_steps(steps, keep);
  return r;
}

CardNavResult with_card(std::vector<std::string> steps, size_t at, int card) {
  return with_cards(std::move(steps), at, {card}, card);
}

std::array<int, 3> canonical_flop(std::array<int, 3> f) {
  std::sort(f.begin(), f.end(), std::greater<int>());
  return f;
}

}  // namespace

std::optional<std::vector<int>> deal_step_cards(std::string_view step) {
  if (!is_deal(step) || (step.size() != 3 && step.size() != 7)) return std::nullopt;
  std::vector<int> out;
  for (size_t i = 1; i + 1 < step.size(); i += 2) {
    const auto c = parse_card(step.substr(i, 2));
    if (!c) return std::nullopt;
    out.push_back(*c);
  }
  return out;
}

std::optional<std::string> flop_step(std::array<int, 3> cards) {
  for (const int c : cards)
    if (c < 0 || c >= kNumCards) return std::nullopt;
  const auto f = canonical_flop(cards);
  if (f[0] == f[1] || f[1] == f[2]) return std::nullopt;
  return deal_token({f[0], f[1], f[2]});
}

std::optional<std::pair<CardMove, bool>> card_move_for(std::string_view id) {
  struct E {
    std::string_view id;
    CardMove m;
    bool outer;
  };
  static constexpr std::array<E, 8> kIds = {{
      {"nav.rank_next", CardMove::kRankUp, false},
      {"nav.rank_prev", CardMove::kRankDown, false},
      {"nav.suit_next", CardMove::kSuitNext, false},
      {"nav.suit_prev", CardMove::kSuitPrev, false},
      {"nav.outer_rank_next", CardMove::kRankUp, true},
      {"nav.outer_rank_prev", CardMove::kRankDown, true},
      {"nav.outer_suit_next", CardMove::kSuitNext, true},
      {"nav.outer_suit_prev", CardMove::kSuitPrev, true},
  }};
  for (const E& e : kIds)
    if (e.id == id) return std::make_pair(e.m, e.outer);
  return std::nullopt;
}

std::optional<int> moved_card(int card, CardMove m, CardMask dead) {
  if (card < 0 || card >= kNumCards) return std::nullopt;
  const int rank = card_rank(card), suit = card_suit(card);
  for (int k = 1; k < (m == CardMove::kRankUp || m == CardMove::kRankDown ? 13 : 4); ++k) {
    int c = card;
    switch (m) {
      case CardMove::kRankUp: c = make_card((rank + k) % 13, suit); break;
      case CardMove::kRankDown: c = make_card((rank + 13 - k) % 13, suit); break;
      case CardMove::kSuitNext: c = make_card(rank, (suit + k) % 4); break;
      case CardMove::kSuitPrev: c = make_card(rank, (suit + 4 - k) % 4); break;
    }
    if (!(dead & (CardMask{1} << c))) return c;
  }
  return std::nullopt;
}

std::vector<std::string> path_steps(std::string_view path) {
  std::vector<std::string> out;
  if (path.empty() || path == "-") return out;
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t end = std::min(path.find('/', pos), path.size());
    out.emplace_back(path.substr(pos, end - pos));
    pos = end + 1;
  }
  return out;
}

std::string join_steps(const std::vector<std::string>& steps, size_t count) {
  count = std::min(count, steps.size());
  if (count == 0) return "-";
  std::string out;
  for (size_t i = 0; i < count; ++i) {
    if (i) out.push_back('/');
    out += steps[i];
  }
  return out;
}

std::vector<DealStep> deal_steps(std::string_view path) {
  std::vector<DealStep> out;
  const auto steps = path_steps(path);
  for (size_t i = 0; i < steps.size(); ++i)
    if (auto c = deal_step_cards(steps[i])) out.push_back({i, c->back(), std::move(*c)});
  return out;
}

CardMask dead_before(std::string_view path, size_t steps, std::span<const int32_t> root_board) {
  CardMask dead = board_mask(root_board);
  for (const DealStep& d : deal_steps(path))
    if (d.step < steps)
      for (const int c : d.cards) dead |= CardMask{1} << c;
  return dead;
}

std::optional<CardNavResult> vertical_path(std::string_view path, std::span<const int32_t> root_board,
                                           CardMove m, bool outer, int flop_slot) {
  const auto deals = deal_steps(path);
  const size_t need = outer ? 2 : 1;
  if (deals.size() < need) return std::nullopt;
  const DealStep d = deals[deals.size() - need];
  if (!d.flop()) {
    const auto c = moved_card(d.card, m, dead_before(path, d.step, root_board));
    if (!c || *c == d.card) return std::nullopt;
    return with_card(path_steps(path), d.step, *c);
  }
  // One card of the flop moves; the other two are dead for it. The flop is then written in canonical order.
  const size_t slot = flop_slot >= 0 && flop_slot < 3 ? size_t(flop_slot) : 2;
  CardMask dead = dead_before(path, d.step, root_board);
  for (size_t k = 0; k < 3; ++k)
    if (k != slot) dead |= CardMask{1} << d.cards[k];
  const auto c = moved_card(d.cards[slot], m, dead);
  if (!c || *c == d.cards[slot]) return std::nullopt;
  std::array<int, 3> f = {d.cards[0], d.cards[1], d.cards[2]};
  f[slot] = *c;
  f = canonical_flop(f);
  return with_cards(path_steps(path), d.step, {f[0], f[1], f[2]}, *c);
}

std::optional<CardNavResult> deal_path(std::string_view path, std::string_view chance_path,
                                       std::span<const int32_t> root_board, int card) {
  if (card < 0 || card >= kNumCards) return std::nullopt;
  const auto steps = path_steps(path);
  const auto prefix = path_steps(chance_path);
  if (prefix.size() > steps.size()) return std::nullopt;
  for (size_t i = 0; i < prefix.size(); ++i)
    if (prefix[i] != steps[i]) return std::nullopt;
  const size_t at = prefix.size();
  if (at < steps.size() && !deal_card(steps[at])) return std::nullopt;  // not a chance node on this line
  if (at < steps.size() && deal_step_cards(steps[at])->size() != 1) return std::nullopt;  // a flop: 3 cards
  if (dead_before(path, at, root_board) & (CardMask{1} << card)) return std::nullopt;
  return with_card(steps, at, card);
}

std::optional<CardNavResult> deal_flop_path(std::string_view path, std::string_view chance_path,
                                            std::span<const int32_t> root_board, std::array<int, 3> cards) {
  if (!flop_step(cards)) return std::nullopt;
  const auto steps = path_steps(path);
  const auto prefix = path_steps(chance_path);
  if (prefix.size() > steps.size()) return std::nullopt;
  for (size_t i = 0; i < prefix.size(); ++i)
    if (prefix[i] != steps[i]) return std::nullopt;
  const size_t at = prefix.size();
  if (at < steps.size()) {
    const auto old = deal_step_cards(steps[at]);
    if (!old || old->size() != 3) return std::nullopt;  // not the flop deal of this line
  }
  const CardMask dead = dead_before(path, at, root_board);
  for (const int c : cards)
    if (dead & (CardMask{1} << c)) return std::nullopt;
  const auto f = canonical_flop(cards);
  return with_cards(steps, at, {f[0], f[1], f[2]}, f[2]);
}

std::optional<std::string> choose_card_target(std::string_view path, bool at_chance) {
  if (at_chance) return std::string(path.empty() ? "-" : path);
  const auto deals = deal_steps(path);
  if (deals.empty()) return std::nullopt;
  return join_steps(path_steps(path), deals.back().step);
}

const std::vector<FlopClass>& flop_classes() {
  static const std::vector<FlopClass> classes = [] {
    std::array<std::array<int, 4>, 24> perms{};
    std::array<int, 4> p = {0, 1, 2, 3};
    for (auto& q : perms) {
      q = p;
      std::next_permutation(p.begin(), p.end());
    }
    std::map<std::array<int, 3>, int> count;
    for (int a = 0; a < kNumCards; ++a)
      for (int b = 0; b < a; ++b)
        for (int c = 0; c < b; ++c) {
          // The representative: the largest canonical triple over the 24 suit relabelings (the high card gets ♠).
          std::array<int, 3> best{-1, -1, -1};
          for (const auto& q : perms) {
            std::array<int, 3> t = {make_card(card_rank(a), q[size_t(card_suit(a))]),
                                    make_card(card_rank(b), q[size_t(card_suit(b))]),
                                    make_card(card_rank(c), q[size_t(card_suit(c))])};
            t = canonical_flop(t);
            if (t > best) best = t;
          }
          ++count[best];
        }
    std::vector<FlopClass> out;
    out.reserve(count.size());
    for (const auto& [cards, n] : count) out.push_back({cards, n});
    return out;
  }();
  return classes;
}

std::optional<std::array<int, 3>> random_flop(uint64_t seed, CardMask dead) {
  const auto& classes = flop_classes();
  auto live = [&](const FlopClass& f) {
    for (const int c : f.cards)
      if (dead & (CardMask{1} << c)) return false;
    return true;
  };
  int64_t total = 0;
  for (const auto& f : classes)
    if (live(f)) total += f.count;
  if (total == 0) return std::nullopt;
  std::mt19937_64 rng(seed);
  int64_t x = std::uniform_int_distribution<int64_t>(0, total - 1)(rng);
  for (const auto& f : classes) {
    if (!live(f)) continue;
    if (x < f.count) return f.cards;
    x -= f.count;
  }
  return std::nullopt;
}

std::optional<std::string> cut_at_token(std::string_view path, size_t changed_step, std::string_view token) {
  const auto steps = path_steps(path);
  for (size_t j = changed_step + 1; j < steps.size(); ++j)
    if (steps[j] == token) return join_steps(steps, j);
  return std::nullopt;
}

}  // namespace gs::app
