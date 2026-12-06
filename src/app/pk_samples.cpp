#include "app/pk_samples.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "app/cards.hpp"

namespace gs::app {

namespace {

// SplitMix64: small, portable, reproducible.
struct Rng {
  uint64_t s;
  uint64_t next() {
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
};

gs::api::Action make_action(gs::api::ActionKind kind, int64_t to, double fraction, const char* label_kind) {
  gs::api::Action a;
  a.kind = kind;
  a.seat = 0;
  a.street_to = to;
  a.total_commit = to;
  a.pot_fraction = fraction;
  const std::string n = std::to_string(to);
  switch (kind) {
    case gs::api::ActionKind::kCheck:
      a.token = "X", a.pio_token = "c", a.label = "Check";
      break;
    case gs::api::ActionKind::kCall:
      a.token = "C", a.pio_token = "c", a.label = "Call";
      break;
    case gs::api::ActionKind::kFold:
      a.token = "F", a.pio_token = "f", a.label = "Fold";
      break;
    default:
      a.token = std::string(kind == gs::api::ActionKind::kRaise ? "R" : kind == gs::api::ActionKind::kAllIn ? "A" : "B") + n;
      a.pio_token = "b" + n;
      a.label = std::string(label_kind) + " " + n;
      break;
  }
  return a;
}

}  // namespace

gs::api::NodeView sample_node(std::span<const int32_t> board, const SampleNodeOptions& o) {
  using gs::api::ActionKind;
  gs::api::NodeView n;
  const double pot = 100;
  const int64_t stack = 1000;
  n.header.path = "S";
  n.header.pio_id = "r:0";
  n.header.kind = gs::api::NodeKind::kDecision;
  n.header.street = board.size() >= 5 ? gs::api::Street::kRiver
                    : board.size() == 4 ? gs::api::Street::kTurn
                                        : gs::api::Street::kFlop;
  n.header.actor = 0;
  n.header.board.assign(board.begin(), board.end());
  n.header.pot = int64_t(pot);
  n.header.stacks = {stack, stack};
  n.header.committed = {50, 50};
  n.seats = {{0, "BB", "OOP"}, {1, "BTN", "IP"}};
  n.resolved_path = n.header.path;
  n.iteration = 100;
  n.values_iteration = 100;

  const int count = std::clamp(o.actions, 1, 8);
  static const double fractions[] = {0.25, 0.33, 0.5, 0.75, 1.0, 1.5};
  auto& acts = n.header.actions;
  if (!o.facing_bet) {
    acts.push_back(make_action(ActionKind::kCheck, 0, 0, ""));
    for (int i = 0; i < count - 1 && i < 6; ++i) {
      const int64_t to = int64_t(std::lround(pot * fractions[i]));
      acts.push_back(make_action(ActionKind::kBet, to, fractions[i], "Bet"));
    }
    if (count == 8) acts.push_back(make_action(ActionKind::kAllIn, stack, double(stack) / pot, "All-in"));
  } else {  // facing a bet of 50: fold, call, raises to 2.5x .. , all-in
    acts.push_back(make_action(ActionKind::kFold, 0, 0, ""));
    if (count > 1) acts.push_back(make_action(ActionKind::kCall, 50, 0, ""));
    const double after = pot + 50 + 50;  // pot after calling
    for (int i = 0; i < count - 3 && i < 6; ++i) {
      const int64_t to = int64_t(std::lround(50 * (2.5 + i)));
      acts.push_back(make_action(ActionKind::kRaise, to, double(to) / after, "Raise to"));
    }
    if (count > 2) acts.push_back(make_action(ActionKind::kAllIn, stack, double(stack) / after, "All-in"));
  }
  const size_t na = acts.size();

  CardMask bm = 0;
  for (const int c : board) bm |= CardMask{1} << c;
  Rng rng{0xC0FFEEull ^ (uint64_t(o.seed) << 17)};
  // Per class: in range or not, a base weight, and a preferred action (so the grid shows structure).
  std::vector<double> class_weight(kNumClasses), class_pref(kNumClasses);
  for (int k = 0; k < kNumClasses; ++k) {
    const bool in = rng.uniform() < o.range_share;
    class_weight[size_t(k)] = in ? (rng.uniform() < 0.7 ? 1.0 : 0.15 + 0.85 * rng.uniform()) : 0.0;
    // Strong hands (top-left) lean to big bets, weak ones to the passive actions.
    const int row = k / kGridSize, col = k % kGridSize;
    class_pref[size_t(k)] = std::clamp(1.0 - double(row + col) / 24.0 + 0.2 * (rng.uniform() - 0.5), 0.0, 1.0);
  }
  const size_t nc = size_t(kNumCombos);
  n.present.assign(2 * nc, 0);
  n.reach.assign(2 * nc, 0.0f);
  n.strategy.assign(na * nc, 0.0f);
  const auto& cls = class_of_combo();
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & bm) continue;
    const int k = cls[size_t(c)];
    for (int s = 0; s < 2; ++s) {
      const double w = s == 0 ? class_weight[size_t(k)] : (rng.uniform() < 0.5 ? 1.0 : 0.0);
      if (w <= 0) continue;
      n.present[size_t(s) * nc + size_t(c)] = 1;
      n.reach[size_t(s) * nc + size_t(c)] = float(w);
    }
    // Mix: a peak at the preferred action, spread over its neighbours, plus noise.
    const double centre = class_pref[size_t(k)] * double(na - 1);
    std::vector<double> mix(na);
    double total = 0;
    for (size_t a = 0; a < na; ++a) {
      const double d = std::fabs(double(a) - centre);
      mix[a] = std::exp(-d * d / 1.5) * (0.6 + 0.8 * rng.uniform());
      total += mix[a];
    }
    for (size_t a = 0; a < na; ++a) n.strategy[a * nc + size_t(c)] = float(mix[a] / total);
  }
  if (o.with_values) {
    n.ev.assign(2 * nc, 0.0f);
    n.equity.assign(2 * nc, 0.0f);
    n.eqr.assign(2 * nc, 0.0f);
    n.action_ev.assign(na * nc, 0.0f);
    for (int c = 0; c < kNumCombos; ++c) {
      const int k = cls[size_t(c)];
      const double strength = class_pref[size_t(k)];
      for (int s = 0; s < 2; ++s) {
        const double eq = std::clamp(s == 0 ? 0.15 + 0.8 * strength : 0.85 - 0.7 * strength + 0.1 * rng.uniform(), 0.0, 1.0);
        const double ev = std::max(0.0, pot * (eq * 1.2 - 0.1));
        n.equity[size_t(s) * nc + size_t(c)] = float(eq);
        n.ev[size_t(s) * nc + size_t(c)] = float(ev);
        n.eqr[size_t(s) * nc + size_t(c)] = float(eq > 0 ? ev / (eq * pot) : 0);
      }
      for (size_t a = 0; a < na; ++a)
        n.action_ev[a * nc + size_t(c)] = float(std::max(0.0, double(n.ev[size_t(c)]) + 3.0 * (double(a) - 1.0) * (strength - 0.5)));
    }
  }
  n.header.action_freq.assign(na, 1.0 / double(na));
  return n;
}

}  // namespace gs::app
