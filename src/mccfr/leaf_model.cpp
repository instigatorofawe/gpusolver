// tree.leaf_model: the EQR factor table and the split of a pot (MC8; docs/design/mc8.md, rules.hpp).
#include <stdexcept>
#include <string>

#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/mccfr/rules.hpp"

namespace gs::mccfr::rules {

// The default realization factors (mc8.md §2). A heuristic table, not a measurement: in position realizes more
// of its equity than out of position, the gap shrinks as the stack-to-pot ratio falls with the pot type (a 4-bet
// pot is close to all-in, a 5-bet+ pot is treated as all-in), and the middle seat of a three-way flop sits
// between the other two. Only the ratios inside a pot matter (the split is normalized).
EqrFactors default_eqr_factors() {
  EqrFactors f;
  //            limped          srp             3bp             4bp             5bp+
  f.heads_up = {{{0.90, 1.08}, {0.88, 1.10}, {0.94, 1.05}, {0.98, 1.02}, {1.00, 1.00}}};
  f.three_way = {{{0.85, 0.95, 1.10},
                  {0.84, 0.95, 1.12},
                  {0.90, 0.98, 1.07},
                  {0.96, 1.00, 1.03},
                  {1.00, 1.00, 1.00}}};
  return f;
}

const char* leaf_kind_name(LeafKind k) { return k == LeafKind::kEqr ? "eqr" : "equity"; }

void eqr_split(int n, const double* factor, const double* equity, double* share) {
  double total = 0;
  for (int i = 0; i < n; ++i) total += factor[i] * equity[i];
  if (!(total > 0)) {
    for (int i = 0; i < n; ++i) share[i] = 1.0 / double(n);
    return;
  }
  for (int i = 0; i < n; ++i) share[i] = factor[i] * equity[i] / total;
}

std::array<double, kMaxSeats> eqr_factors_at(const PreflopTree& tree, int32_t id) {
  const Node& nd = tree.node(id);
  if (nd.kind != NodeKind::kFlopRoot) throw std::invalid_argument("eqr_factors_at: " + tree.path(id) + " is not a flop root");
  std::array<double, kMaxSeats> f{};
  int with_chips[kMaxSeats], k = 0;
  for (int s = 0; s < tree.seats(); ++s) {
    if (!tree.is_live(id, s)) continue;
    if (tree.behind(id, s) > 0) with_chips[k++] = s;
    else f[size_t(s)] = 1.0;  // all-in: it cannot be bet off its equity
  }
  if (k < 2 || k > kEqrMaxPlayers)
    throw std::invalid_argument("EQR leaves need 2 or 3 seats with chips behind at a flop root; " + tree.path(id) +
                                " has " + std::to_string(k));
  for (int i = 0; i < k; ++i) f[size_t(with_chips[i])] = tree.spot().leaf.factor(nd.pot_type, k, i);
  return f;
}

}  // namespace gs::mccfr::rules
