#include "app/card_nav.hpp"

#include <array>

namespace gs::app {

namespace {

bool is_deal(std::string_view step) { return step.size() >= 3 && step[0] == 'D'; }

std::optional<int> deal_card(std::string_view step) {
  // One card per HU postflop deal step ("D8d"); a multi-card deal is not a browsable chance node here.
  if (!is_deal(step) || step.size() != 3) return std::nullopt;
  return parse_card(step.substr(1));
}

std::string deal_token(int card) { return "D" + card_name(card); }

// The result of setting the card of deal step `at` to `card` in `steps` (the rest kept, cut at a later deal
// of the same card).
CardNavResult with_card(std::vector<std::string> steps, size_t at, int card) {
  CardNavResult r;
  r.card = card;
  r.step = at;
  if (at == steps.size())
    steps.push_back(deal_token(card));
  else
    steps[at] = deal_token(card);
  size_t keep = steps.size();
  for (size_t j = at + 1; j < steps.size(); ++j)
    if (const auto c = deal_card(steps[j]); c && *c == card) {
      keep = j;
      r.truncated = true;
      r.note = card_name(card) + " is dealt later on this line; stopped at that chance node";
      break;
    }
  r.path = join_steps(steps, keep);
  return r;
}

}  // namespace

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
    if (const auto c = deal_card(steps[i])) out.push_back({i, *c});
  return out;
}

CardMask dead_before(std::string_view path, size_t steps, std::span<const int32_t> root_board) {
  CardMask dead = board_mask(root_board);
  for (const DealStep& d : deal_steps(path))
    if (d.step < steps) dead |= CardMask{1} << d.card;
  return dead;
}

std::optional<CardNavResult> vertical_path(std::string_view path, std::span<const int32_t> root_board,
                                           CardMove m, bool outer) {
  const auto deals = deal_steps(path);
  const size_t need = outer ? 2 : 1;
  if (deals.size() < need) return std::nullopt;
  const DealStep d = deals[deals.size() - need];
  const auto c = moved_card(d.card, m, dead_before(path, d.step, root_board));
  if (!c || *c == d.card) return std::nullopt;
  return with_card(path_steps(path), d.step, *c);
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
  if (dead_before(path, at, root_board) & (CardMask{1} << card)) return std::nullopt;
  return with_card(steps, at, card);
}

std::optional<std::string> choose_card_target(std::string_view path, bool at_chance) {
  if (at_chance) return std::string(path.empty() ? "-" : path);
  const auto deals = deal_steps(path);
  if (deals.empty()) return std::nullopt;
  return join_steps(path_steps(path), deals.back().step);
}

std::optional<std::string> cut_at_token(std::string_view path, size_t changed_step, std::string_view token) {
  const auto steps = path_steps(path);
  for (size_t j = changed_step + 1; j < steps.size(); ++j)
    if (steps[j] == token) return join_steps(steps, j);
  return std::nullopt;
}

}  // namespace gs::app
