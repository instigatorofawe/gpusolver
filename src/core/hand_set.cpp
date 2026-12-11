#include "gpusolver/hand_set.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <string>

namespace gs {

namespace {
void push(HandSet& s, HandIndex id, const HoleCards& h, float w) {
  s.ids.push_back(id);
  s.cards.push_back(h);
  s.masks.push_back(h.mask());
  s.weights.push_back(w);
}
}  // namespace

HandSet hand_set_from_dense(const HandSpace& space, std::span<const float> dense, CardMask dead) {
  if (dense.size() != size_t(space.size()))
    throw std::invalid_argument("hand_set_from_dense: " + std::to_string(dense.size()) + " weights for a space of " +
                                std::to_string(space.size()));
  HandSet s;
  s.k = space.cards();
  space.for_each_live(dead, [&](HandIndex id, const HoleCards& h) {
    const float w = dense[id];
    if (!std::isfinite(w) || w < 0.f) throw std::invalid_argument("hand_set_from_dense: weight not finite or < 0");
    if (w > 0.f) push(s, id, h, w);
  });
  return s;
}

HandSet make_hand_set(int k, std::span<const HoleCards> hands, std::span<const float> weights) {
  if (k < 2 || k > kMaxHandCards) throw std::invalid_argument("make_hand_set: k must be 2..6");
  if (hands.size() != weights.size()) throw std::invalid_argument("make_hand_set: weights must match hands");
  std::vector<std::pair<HandIndex, size_t>> order;
  order.reserve(hands.size());
  for (size_t i = 0; i < hands.size(); ++i) {
    const HoleCards& h = hands[i];
    if (h.k != k) throw std::invalid_argument("make_hand_set: hand with the wrong number of cards");
    for (int c = 0; c < k; ++c)
      if (h.c[size_t(c)] >= kNumCards || (c > 0 && h.c[size_t(c)] <= h.c[size_t(c - 1)]))
        throw std::invalid_argument("make_hand_set: hand cards must be distinct, ascending and < 52");
    if (!std::isfinite(weights[i]) || weights[i] < 0.f)
      throw std::invalid_argument("make_hand_set: weight not finite or < 0");
    if (weights[i] > 0.f) order.push_back({colex_index(h), i});
  }
  std::sort(order.begin(), order.end());
  HandSet s;
  s.k = k;
  for (size_t j = 0; j < order.size(); ++j) {
    if (j > 0 && order[j].first == order[j - 1].first) throw std::invalid_argument("make_hand_set: duplicate hand");
    push(s, order[j].first, hands[order[j].second], weights[order[j].second]);
  }
  return s;
}

HandSet hand_set_from_holes(const PrivateHands& ph, std::vector<int>* to_input) {
  std::vector<std::pair<HandIndex, int>> order;
  order.reserve(ph.hands.size());
  for (size_t i = 0; i < ph.hands.size(); ++i) {
    const Hole h = ph.hands[i];
    HoleCards hc;
    hc.k = 2;
    hc.c[0] = std::min(h.c1, h.c2);
    hc.c[1] = std::max(h.c1, h.c2);
    order.push_back({colex_index(hc), int(i)});
  }
  std::sort(order.begin(), order.end());
  HandSet s;
  s.k = 2;
  if (to_input) to_input->clear();
  for (size_t j = 0; j < order.size(); ++j) {
    if (j > 0 && order[j].first == order[j - 1].first) throw std::invalid_argument("hand_set_from_holes: duplicate hand");
    const int i = order[j].second;
    const float w = i < int(ph.weights.size()) ? ph.weights[size_t(i)] : 1.f;
    push(s, order[j].first, colex_hand(order[j].first, 2), w);
    if (to_input) to_input->push_back(i);
  }
  return s;
}

}  // namespace gs
