// Sampled 3-way blueprint flop evaluator (bp3_eval.hpp).
#include "mccfr_engine/bp3_eval.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "mccfr_engine/flop_game.hpp"

namespace gs::mccfr::nlhe {

void check_mw3_policy_parity(const spot::MultiwayTree& tree, const session::AbstractRootPolicy& policy) {
  if (policy.players != 3) {
    throw std::invalid_argument("check_mw3_policy_parity: expected a 3-way abstract policy");
  }
  if (tree.size() != policy.mw_nodes.size()) {
    throw std::invalid_argument("the projected 3-way tree has " + std::to_string(tree.size()) +
                                " nodes, the blueprint's postflop template " + std::to_string(policy.mw_nodes.size()));
  }
  if (policy.first.size() != tree.size()) {
    throw std::invalid_argument("check_mw3_policy_parity: policy.first has " + std::to_string(policy.first.size()) +
                                " entries, expected " + std::to_string(tree.size()));
  }
  for (uint32_t n = 0; n < tree.size(); ++n) {
    const spot::MwNode& a = tree.node(n);
    const session::TemplateNodeMeta& b = policy.mw_nodes[n];
    bool commit_eq = true;
    for (int s = 0; s < 3; ++s) {
      if (a.commit[size_t(s)] != b.commit[size_t(s)]) commit_eq = false;
    }
    if (a.kind != b.kind || a.street != b.street || a.player != b.player || a.num_children != b.num_children ||
        a.parent != b.parent || !(a.action == b.action) || !commit_eq) {
      throw std::invalid_argument("the projected 3-way tree differs from the blueprint's template at node " +
                                  std::to_string(n));
    }
    if (a.kind == gs::NodeKind::kDecision) {
      const int si = street_index(a.street);
      if (si < 0 || si > 2) {
        throw std::invalid_argument("check_mw3_policy_parity: invalid street at decision node " + std::to_string(n));
      }
      const uint32_t nb = policy.buckets[size_t(si)];
      if (nb == 0 || a.num_children == 0) {
        throw std::invalid_argument("check_mw3_policy_parity: zero buckets or actions at decision node " +
                                    std::to_string(n));
      }
      const uint64_t off = policy.first[n];
      const uint64_t need = uint64_t(nb) * uint64_t(a.num_children);
      if (off > policy.rows.size() || need > policy.rows.size() - off) {
        throw std::invalid_argument("check_mw3_policy_parity: policy rows truncated or out of range at node " +
                                    std::to_string(n));
      }
    }
  }
}

SampledEval3Result evaluate_sampled_flop3(const spot::MultiwaySpot& spot, const session::AbstractRootPolicy& policy,
                                          const SampledEval3Options& opts) {
  if (opts.deals < 1) throw std::invalid_argument("evaluate_sampled_flop3: deals must be at least 1");
  if (policy.players != 3) throw std::invalid_argument("evaluate_sampled_flop3: policy must be 3-way");

  const auto t0 = std::chrono::steady_clock::now();

  FlopGame::BucketFn bucket_fn = policy.single_bucket;
  if (!bucket_fn) {
    if (!policy.board_buckets) {
      throw std::invalid_argument("evaluate_sampled_flop3: policy has no bucket lookup callback");
    }
    bucket_fn = [&policy](int slot, Hole hole, const Card* board) -> uint16_t {
      std::array<uint16_t, kNumCombos> tmp{};
      policy.board_buckets(std::span<const Card>(board, size_t(slot + 3)), tmp);
      return tmp[size_t(combo_index(hole))];
    };
  }

  const FlopGame game(spot, policy.buckets, std::move(bucket_fn));
  check_mw3_policy_parity(game.template_tree(), policy);

  const SampledFlopGame sampled(game, opts.deals, opts.seed);
  auto pol_fn = [&](uint32_t node, uint32_t cls, double* out) {
    const uint8_t k = policy.num_actions(node);
    const float* row = policy.row(node, cls);
    for (uint8_t a = 0; a < k; ++a) out[a] = double(row[a]);
  };
  const ExactResult ex = evaluate_exact(sampled, pol_fn);

  SampledEval3Result res;
  res.deals = opts.deals;
  res.seed = opts.seed;
  res.pot = double(spot.tree.starting_pot);
  res.bb = spot.bb / spot.chip_unit;
  for (int p = 0; p < 3; ++p) {
    res.value[size_t(p)] = ex.value[size_t(p)];
    res.best_response[size_t(p)] = ex.best_response[size_t(p)];
    res.gain[size_t(p)] = std::max(0.0, ex.best_response[size_t(p)] - ex.value[size_t(p)]);
    res.gain_pct[size_t(p)] = res.pot > 0.0 ? 100.0 * res.gain[size_t(p)] / res.pot : 0.0;
  }
  res.nash_conv = res.gain[0] + res.gain[1] + res.gain[2];
  res.nash_conv_pct = res.pot > 0.0 ? 100.0 * res.nash_conv / res.pot : 0.0;
  res.mean_gain_pct = res.nash_conv_pct / 3.0;
  res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return res;
}

}  // namespace gs::mccfr::nlhe
