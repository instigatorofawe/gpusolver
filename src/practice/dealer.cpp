// TR1 (docs/design/trainer.md §7.1): seeded Philox dealer with weighted ranges, card removal, and flop sets.
#include "practice/dealer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/philox.hpp"

namespace gs::practice {

namespace {

// Samples one combo index from a Walker alias table in O(1).
uint16_t sample_alias(const std::vector<uint16_t>& combos, const std::vector<double>& prob,
                      const std::vector<uint32_t>& alias, mccfr::RngStream& rng) {
  const uint32_t i = rng.below(uint32_t(combos.size()));
  const double u = rng.uniform();
  return (u < prob[i]) ? combos[i] : combos[alias[i]];
}

// Backtracking feasibility check: returns true iff there exists at least one pairwise-disjoint assignment
// of hole combos (one per seat) avoiding `blocked_mask`. Orders seats by fewest available combos first (MRV).
bool check_dealable_for_board(const std::vector<std::vector<uint16_t>>& seat_combos, CardMask blocked_mask,
                              std::array<uint16_t, 10>* witness = nullptr) {
  const int n = int(seat_combos.size());
  for (int s = 0; s < n; ++s) {
    if (seat_combos[size_t(s)].empty()) return false;
  }

  // Fast greedy pass first (succeeds immediately for typical poker ranges).
  {
    CardMask used = blocked_mask;
    std::array<uint16_t, 10> picked{};
    bool ok = true;
    for (int s = 0; s < n; ++s) {
      bool found = false;
      for (uint16_t c : seat_combos[size_t(s)]) {
        const CardMask m = combo_mask(c);
        if ((m & used) == 0) {
          used |= m;
          picked[size_t(s)] = c;
          found = true;
          break;
        }
      }
      if (!found) {
        ok = false;
        break;
      }
    }
    if (ok) {
      if (witness) *witness = picked;
      return true;
    }
  }

  // Order seats by ascending range size (MRV) for exact backtracking.
  std::vector<int> order(static_cast<size_t>(n));
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(), [&](int a, int b) {
    return seat_combos[size_t(a)].size() < seat_combos[size_t(b)].size();
  });

  std::array<uint16_t, 10> picked{};
  uint64_t steps = 0;
  constexpr uint64_t kStepCap = 2'000'000;

  auto dfs = [&](auto&& self, int depth, CardMask used) -> bool {
    if (depth == n) return true;
    if (++steps > kStepCap) return false;
    const int s = order[size_t(depth)];
    for (uint16_t c : seat_combos[size_t(s)]) {
      const CardMask m = combo_mask(c);
      if ((m & used) == 0) {
        picked[size_t(s)] = c;
        if (self(self, depth + 1, used | m)) return true;
      }
    }
    return false;
  };

  if (dfs(dfs, 0, blocked_mask)) {
    if (witness) *witness = picked;
    return true;
  }
  return false;
}

std::vector<double> marginal_for_board(int seat, int num_seats, bool full_deck,
                                       const std::vector<std::vector<float>>& raw_weights, CardMask board_mask) {
  std::vector<double> out(size_t(kNumCombos), 0.0);
  if (full_deck) {
    const int rem_cards = kNumCards - popcount(board_mask);
    if (rem_cards < 2) return {};
    const double total = double(rem_cards) * double(rem_cards - 1) * 0.5;
    const double p = 1.0 / total;
    for (int c = 0; c < kNumCombos; ++c) {
      if ((combo_mask(c) & board_mask) == 0) out[size_t(c)] = p;
    }
    return out;
  }

  if (num_seats != 2) return {};

  const int opp = 1 - seat;
  const auto& w0 = raw_weights[size_t(seat)];
  const auto& w1 = raw_weights[size_t(opp)];

  double total_opp = 0.0;
  std::array<double, kNumCards> card_opp{};
  std::array<double, kNumCombos> live_opp{};
  for (int h = 0; h < kNumCombos; ++h) {
    if ((combo_mask(h) & board_mask) != 0) continue;
    const double w = w1[size_t(h)] > 0.0f ? double(w1[size_t(h)]) : 0.0;
    if (w <= 0.0) continue;
    live_opp[size_t(h)] = w;
    total_opp += w;
    const Hole hole = combo_hole(h);
    card_opp[size_t(hole.c1)] += w;
    card_opp[size_t(hole.c2)] += w;
  }

  double norm = 0.0;
  for (int h = 0; h < kNumCombos; ++h) {
    if ((combo_mask(h) & board_mask) != 0) continue;
    const double w = w0[size_t(h)] > 0.0f ? double(w0[size_t(h)]) : 0.0;
    if (w <= 0.0) continue;
    const Hole hole = combo_hole(h);
    double compat = total_opp - card_opp[size_t(hole.c1)] - card_opp[size_t(hole.c2)] + live_opp[size_t(h)];
    if (compat < 0.0) compat = 0.0;
    const double mass = w * compat;
    out[size_t(h)] = mass;
    norm += mass;
  }

  if (!(norm > 0.0)) return {};
  const double inv = 1.0 / norm;
  for (double& v : out) v *= inv;
  return out;
}

}  // namespace

bool Dealer::build_alias(const std::vector<float>& weights, uint64_t blocked_mask, AliasTable& out) {
  out.combos.clear();
  out.prob.clear();
  out.alias.clear();
  out.total_weight = 0.0;

  if (weights.size() != size_t(kNumCombos)) return false;

  std::vector<double> w_live;
  w_live.reserve(size_t(kNumCombos));
  out.combos.reserve(size_t(kNumCombos));

  double total = 0.0;
  for (int c = 0; c < kNumCombos; ++c) {
    if ((combo_mask(c) & blocked_mask) != 0) continue;
    const float wf = weights[size_t(c)];
    if (wf > 0.0f) {
      out.combos.push_back(uint16_t(c));
      w_live.push_back(double(wf));
      total += double(wf);
    }
  }
  if (out.combos.empty() || !(total > 0.0)) return false;

  const size_t n = out.combos.size();
  out.total_weight = total;
  out.prob.assign(n, 0.0);
  out.alias.assign(n, 0u);

  std::vector<double> scaled(n);
  std::vector<uint32_t> small;
  std::vector<uint32_t> large;
  small.reserve(n);
  large.reserve(n);

  const double scale = double(n) / total;
  for (size_t i = 0; i < n; ++i) {
    scaled[i] = w_live[i] * scale;
    if (scaled[i] < 1.0) {
      small.push_back(uint32_t(i));
    } else {
      large.push_back(uint32_t(i));
    }
  }

  while (!small.empty() && !large.empty()) {
    const uint32_t l = small.back();
    small.pop_back();
    const uint32_t g = large.back();
    large.pop_back();

    out.prob[l] = scaled[l];
    out.alias[l] = g;
    scaled[g] = (scaled[g] + scaled[l]) - 1.0;
    if (scaled[g] < 1.0) {
      small.push_back(g);
    } else {
      large.push_back(g);
    }
  }

  for (uint32_t i : large) {
    out.prob[i] = 1.0;
    out.alias[i] = i;
  }
  for (uint32_t i : small) {
    out.prob[i] = 1.0;
    out.alias[i] = i;
  }
  return true;
}

bool Dealer::init(int num_seats, const std::vector<std::vector<float>>& seat_weights,
                  std::span<const Card> fixed_board, const std::vector<FlopEntry>& flops,
                  api::FlopDrawMode draw_mode, std::string& err) {
  err.clear();
  num_seats_ = 0;
  dealable_ = false;
  full_deck_ = true;
  raw_weights_.clear();
  fixed_board_.clear();
  flops_.clear();
  flop_cdf_.clear();
  fixed_aliases_.clear();

  if (num_seats < 2 || num_seats > 10) {
    err = "dealer: num_seats must be in [2, 10]";
    return false;
  }

  if (!flops.empty()) {
    double total_w = 0.0;
    flop_cdf_.reserve(flops.size());
    for (size_t i = 0; i < flops.size(); ++i) {
      const auto& fe = flops[i];
      CardMask fm = 0;
      for (int k = 0; k < 3; ++k) {
        if (fe.flop[size_t(k)] >= kNumCards) {
          err = "dealer: flop card out of range";
          return false;
        }
        const CardMask bit = card_bit(fe.flop[size_t(k)]);
        if ((fm & bit) != 0) {
          err = "dealer: duplicate card in flop";
          return false;
        }
        fm |= bit;
      }
      if (!std::isfinite(fe.weight) || fe.weight < 0.0) {
        err = "dealer: invalid flop weight";
        return false;
      }
      const double w = (draw_mode == api::FlopDrawMode::kUniform) ? 1.0 : fe.weight;
      total_w += w;
      flop_cdf_.push_back(total_w);
    }
    if (!(total_w > 0.0)) {
      err = "dealer: flop set has zero total weight";
      return false;
    }
    for (double& c : flop_cdf_) c /= total_w;
    flop_cdf_.back() = 1.0;
    flops_ = flops;
  } else {
    if (fixed_board.size() > 5) {
      err = "dealer: fixed_board cannot have more than 5 cards";
      return false;
    }
    CardMask bm = 0;
    for (Card c : fixed_board) {
      if (c >= kNumCards) {
        err = "dealer: fixed_board card out of range";
        return false;
      }
      if ((bm & card_bit(c)) != 0) {
        err = "dealer: duplicate card in fixed_board";
        return false;
      }
      bm |= card_bit(c);
    }
    fixed_board_.assign(fixed_board.begin(), fixed_board.end());
  }

  if (seat_weights.empty()) {
    full_deck_ = true;
  } else {
    if (int(seat_weights.size()) != num_seats) {
      err = "dealer: seat_weights size must match num_seats";
      return false;
    }
    for (int s = 0; s < num_seats; ++s) {
      if (seat_weights[size_t(s)].size() != size_t(kNumCombos)) {
        err = "dealer: seat_weights[" + std::to_string(s) + "] must have 1326 entries";
        return false;
      }
      for (float w : seat_weights[size_t(s)]) {
        if (!std::isfinite(w) || w < -1e-6f) {
          err = "dealer: negative or non-finite weight in seat_weights[" + std::to_string(s) + "]";
          return false;
        }
      }
    }
    full_deck_ = false;
    raw_weights_ = seat_weights;

    if (flops_.empty()) {
      const CardMask bm = mask_of(fixed_board_);
      fixed_aliases_.resize(size_t(num_seats));
      std::vector<std::vector<uint16_t>> seat_combos(static_cast<size_t>(num_seats));
      for (int s = 0; s < num_seats; ++s) {
        if (!build_alias(raw_weights_[size_t(s)], bm, fixed_aliases_[size_t(s)])) {
          err = "dealer: seat " + std::to_string(s) + " has no unblocked combos";
          return false;
        }
        seat_combos[size_t(s)] = fixed_aliases_[size_t(s)].combos;
      }
      if (!check_dealable_for_board(seat_combos, bm)) {
        err = "dealer: ranges cannot be dealt simultaneously without card collisions";
        return false;
      }
    } else {
      // Verify every positive-weight flop in the flop set is dealable.
      double prev_cdf = 0.0;
      for (size_t fi = 0; fi < flops_.size(); ++fi) {
        const double w = flop_cdf_[fi] - prev_cdf;
        prev_cdf = flop_cdf_[fi];
        if (!(w > 0.0)) continue;
        const CardMask bm = card_bit(flops_[fi].flop[0]) | card_bit(flops_[fi].flop[1]) | card_bit(flops_[fi].flop[2]);
        std::vector<std::vector<uint16_t>> seat_combos(static_cast<size_t>(num_seats));
        for (int s = 0; s < num_seats; ++s) {
          AliasTable tmp;
          if (!build_alias(raw_weights_[size_t(s)], bm, tmp)) {
            err = "dealer: seat " + std::to_string(s) + " has no unblocked combos on flop #" + std::to_string(fi);
            return false;
          }
          seat_combos[size_t(s)] = std::move(tmp.combos);
        }
        if (!check_dealable_for_board(seat_combos, bm)) {
          err = "dealer: ranges cannot be dealt without collisions on flop #" + std::to_string(fi);
          return false;
        }
      }
    }
  }

  num_seats_ = num_seats;
  dealable_ = true;
  return true;
}

DealResult Dealer::deal(uint64_t session_seed, uint64_t hand_index) const {
  return deal_impl(session_seed, hand_index);
}

DealResult Dealer::deal_with_seed(uint64_t hand_seed) const {
  return deal_impl(hand_seed, 0);
}

DealResult Dealer::deal_impl(uint64_t seed, uint64_t t) const {
  DealResult res;
  if (!dealable_) return res;

  res.num_seats = num_seats_;
  mccfr::RngStream rng(seed, t, 0, mccfr::RngPurpose::kTraversal);

  // 1. Initial board (fixed or drawn from flop set).
  if (!flops_.empty()) {
    const double u = rng.uniform();
    auto it = std::lower_bound(flop_cdf_.begin(), flop_cdf_.end(), u);
    size_t fi = (it == flop_cdf_.end()) ? (flops_.size() - 1) : size_t(it - flop_cdf_.begin());
    // Skip zero-weight entries if u == 0 landed on one.
    while (fi + 1 < flops_.size() && flop_cdf_[fi] <= u) ++fi;
    res.flop_index = int(fi);
    res.initial_board_cards = 3;
    res.board[0] = flops_[fi].flop[0];
    res.board[1] = flops_[fi].flop[1];
    res.board[2] = flops_[fi].flop[2];
  } else {
    res.flop_index = -1;
    res.initial_board_cards = int(fixed_board_.size());
    for (int i = 0; i < res.initial_board_cards; ++i) {
      res.board[size_t(i)] = fixed_board_[size_t(i)];
    }
  }

  CardMask board_mask = 0;
  for (int i = 0; i < res.initial_board_cards; ++i) {
    board_mask |= card_bit(res.board[size_t(i)]);
  }

  // 2. Deal hole cards and remaining board cards.
  if (full_deck_) {
    std::array<Card, kNumCards> deck{};
    int rem = 0;
    for (int c = 0; c < kNumCards; ++c) {
      if ((board_mask & card_bit(Card(c))) == 0) deck[size_t(rem++)] = Card(c);
    }
    const int need_board = 5 - res.initial_board_cards;
    const int need = 2 * num_seats_ + need_board;
    for (int i = 0; i < need; ++i) {
      const uint32_t j = uint32_t(i) + rng.below(uint32_t(rem - i));
      std::swap(deck[size_t(i)], deck[size_t(j)]);
    }
    for (int s = 0; s < num_seats_; ++s) {
      res.combos[size_t(s)] = uint16_t(combo_index(deck[size_t(2 * s)], deck[size_t(2 * s + 1)]));
    }
    for (int b = 0; b < need_board; ++b) {
      res.board[size_t(res.initial_board_cards + b)] = deck[size_t(2 * num_seats_ + b)];
    }
    return res;
  }

  // Weighted-range mode: Walker alias sampling with card-removal rejection.
  std::vector<AliasTable> local_aliases;
  const std::vector<AliasTable>* aliases = &fixed_aliases_;
  if (!flops_.empty()) {
    local_aliases.resize(size_t(num_seats_));
    for (int s = 0; s < num_seats_; ++s) {
      build_alias(raw_weights_[size_t(s)], board_mask, local_aliases[size_t(s)]);
    }
    aliases = &local_aliases;
  }

  CardMask used_holes = 0;
  bool accepted = false;
  constexpr int kMaxAttempts = 1'000'000;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    used_holes = 0;
    bool clash = false;
    for (int s = 0; s < num_seats_; ++s) {
      const auto& at = (*aliases)[size_t(s)];
      const uint16_t c = sample_alias(at.combos, at.prob, at.alias, rng);
      const CardMask m = combo_mask(c);
      if ((m & used_holes) != 0) {
        clash = true;
        break;
      }
      res.combos[size_t(s)] = c;
      used_holes |= m;
    }
    if (!clash) {
      accepted = true;
      break;
    }
  }

  if (!accepted) {
    // Extremely rare fallback if rejection cap was hit on a tightly constrained range.
    std::vector<std::vector<uint16_t>> seat_combos(static_cast<size_t>(num_seats_));
    for (int s = 0; s < num_seats_; ++s) seat_combos[size_t(s)] = (*aliases)[size_t(s)].combos;
    std::array<uint16_t, 10> witness{};
    if (check_dealable_for_board(seat_combos, board_mask, &witness)) {
      used_holes = 0;
      for (int s = 0; s < num_seats_; ++s) {
        res.combos[size_t(s)] = witness[size_t(s)];
        used_holes |= combo_mask(witness[size_t(s)]);
      }
    }
  }

  // Complete remaining board cards uniformly from remaining deck.
  const CardMask used = board_mask | used_holes;
  std::array<Card, kNumCards> deck{};
  int rem = 0;
  for (int c = 0; c < kNumCards; ++c) {
    if ((used & card_bit(Card(c))) == 0) deck[size_t(rem++)] = Card(c);
  }
  const int need_board = 5 - res.initial_board_cards;
  for (int i = 0; i < need_board; ++i) {
    const uint32_t j = uint32_t(i) + rng.below(uint32_t(rem - i));
    std::swap(deck[size_t(i)], deck[size_t(j)]);
    res.board[size_t(res.initial_board_cards + i)] = deck[size_t(i)];
  }
  return res;
}

std::vector<double> Dealer::seat_marginal_probs(int seat) const {
  if (!dealable_ || seat < 0 || seat >= num_seats_) return {};
  if (!full_deck_ && num_seats_ > 2) return {};

  if (flops_.empty()) {
    return marginal_for_board(seat, num_seats_, full_deck_, raw_weights_, mask_of(fixed_board_));
  }

  // Exact mixture over the flop set using flop draw weights.
  std::vector<double> out(size_t(kNumCombos), 0.0);
  double prev_cdf = 0.0;
  for (size_t fi = 0; fi < flops_.size(); ++fi) {
    const double pf = flop_cdf_[fi] - prev_cdf;
    prev_cdf = flop_cdf_[fi];
    if (!(pf > 0.0)) continue;
    const CardMask bm = card_bit(flops_[fi].flop[0]) | card_bit(flops_[fi].flop[1]) | card_bit(flops_[fi].flop[2]);
    const std::vector<double> sub = marginal_for_board(seat, num_seats_, full_deck_, raw_weights_, bm);
    if (sub.empty()) return {};
    for (int c = 0; c < kNumCombos; ++c) out[size_t(c)] += pf * sub[size_t(c)];
  }
  return out;
}

}  // namespace gs::practice
