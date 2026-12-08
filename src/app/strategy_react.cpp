#include "app/strategy_react.hpp"

#include <algorithm>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/line_view.hpp"
#include "app/pk_combo.hpp"

namespace gs::app {

ReactData compute_strategy_react(const gs::api::NodeView& node,
                                 const std::vector<std::shared_ptr<const gs::api::NodeView>>& children,
                                 const ActionPalette& palette, BandOrder band_order, const NumberFormat& format) {
  ReactData out;
  const int actor = node.header.actor;
  const int na = int(node.header.actions.size());
  if (node.header.kind != gs::api::NodeKind::kDecision || actor < 0 || actor >= int(node.seats.size()) || na <= 0)
    return out;
  out.actor = actor;
  out.branches.resize(size_t(na));

  const float* hero_reach = hand_row(node.reach, actor);
  const bool has_hero_strat = int(node.strategy.size()) == na * kNumCombos;

  for (int a = 0; a < na; ++a) {
    ReactBranch& br = out.branches[size_t(a)];
    br.hero_action = a;
    if (size_t(a) >= children.size() || !children[size_t(a)]) continue;
    const gs::api::NodeView& child = *children[size_t(a)];
    if (!child.status.ok() || child.header.kind != gs::api::NodeKind::kDecision) continue;
    const int opp = child.header.actor;
    const int nr = int(child.header.actions.size());
    if (opp < 0 || opp == actor || opp >= int(child.seats.size()) || nr <= 0) continue;
    if (int(child.strategy.size()) != nr * kNumCombos) continue;
    const float* opp_reach = hand_row(child.reach, opp);
    if (!opp_reach) continue;

    const CardMask board = board_mask(child.header.board);
    const std::vector<int> r_order = band_permutation(child.header.actions, band_order);
    const std::vector<Rgb> r_colors = palette.colors(child.header.actions);

    br.has_react = true;
    br.opponent = opp;
    std::vector<float> present_opp(size_t(kNumCombos), 0.0f);
    for (int d = 0; d < kNumCombos; ++d) {
      if (present_at(child, opp, d) && !(combo_mask(d) & board)) present_opp[size_t(d)] = opp_reach[d];
    }
    br.combo_mass = matchups(present_opp.data(), board);
    br.reactions.reserve(r_order.size());
    br.combo_prob.resize(r_order.size(), std::vector<float>(size_t(kNumCombos), 0.0f));

    std::vector<float> weighted_opp(size_t(kNumCombos), 0.0f);
    std::vector<double> agg_num(r_order.size(), 0.0);
    double agg_den = 0.0;

    for (size_t ri = 0; ri < r_order.size(); ++ri) {
      const int ra = r_order[ri];
      ReactActionInfo info;
      info.react_action = ra;
      info.label = sized_action_label(child.header.actions[size_t(ra)], format);
      info.short_label = short_action(child.header.actions[size_t(ra)]);
      info.color = r_colors[size_t(ra)];
      br.reactions.push_back(std::move(info));

      const float* r_strat = child.strategy.data() + size_t(ra) * size_t(kNumCombos);
      for (int d = 0; d < kNumCombos; ++d) {
        weighted_opp[size_t(d)] = present_opp[size_t(d)] * r_strat[d];
      }
      const std::vector<double> r_mass = matchups(weighted_opp.data(), board);
      for (int c = 0; c < kNumCombos; ++c) {
        const double m = br.combo_mass[size_t(c)];
        if (m > 1e-12) {
          br.combo_prob[ri][size_t(c)] = float(std::clamp(r_mass[size_t(c)] / m, 0.0, 1.0));
        }
      }
      if (hero_reach && has_hero_strat) {
        const float* h_strat = node.strategy.data() + size_t(a) * size_t(kNumCombos);
        for (int c = 0; c < kNumCombos; ++c) {
          if (!present_at(node, actor, c)) continue;
          const double hw = double(hero_reach[c]) * double(h_strat[c]);
          if (hw <= 0) continue;
          agg_num[ri] += hw * r_mass[size_t(c)];
          if (ri == 0) agg_den += hw * br.combo_mass[size_t(c)];
        }
      }
    }

    // Fallback aggregate from child's own action_freq when hero_reach/mass vanishes.
    if (agg_den <= 1e-12) {
      for (size_t ri = 0; ri < r_order.size(); ++ri) {
        const int ra = r_order[ri];
        if (size_t(ra) < child.action_freq_real.size())
          br.reactions[ri].aggregate_prob = child.action_freq_real[size_t(ra)];
        else if (size_t(ra) < child.action_freq.size())
          br.reactions[ri].aggregate_prob = child.action_freq[size_t(ra)];
      }
    } else {
      for (size_t ri = 0; ri < r_order.size(); ++ri) br.reactions[ri].aggregate_prob = agg_num[ri] / agg_den;
    }

    br.summary = "opp ";
    for (size_t ri = 0; ri < br.reactions.size(); ++ri) {
      if (ri) br.summary += " · ";
      br.summary += br.reactions[ri].short_label + " " + NumberFormat::percent(br.reactions[ri].aggregate_prob, 1);
    }
  }
  return out;
}

}  // namespace gs::app
