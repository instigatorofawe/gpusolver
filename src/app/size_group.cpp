#include "app/size_group.hpp"

#include <algorithm>
#include <array>

#include "app/line_view.hpp"
#include "app/pk_combo.hpp"

namespace gs::app {

namespace {

using gs::api::Action;
using gs::api::ActionKind;
using gs::api::SizeBucket;

bool is_aggressive(ActionKind k) {
  return k == ActionKind::kBet || k == ActionKind::kRaise || k == ActionKind::kAllIn;
}

const char* bucket_name(SizeBucket b) {
  switch (b) {
    case SizeBucket::kSmall:
      return "Small";
    case SizeBucket::kMedium:
      return "Medium";
    case SizeBucket::kLarge:
      return "Large";
    case SizeBucket::kOverbet:
      return "Overbet";
    case SizeBucket::kAllIn:
      return "All-in";
    case SizeBucket::kNone:
      break;
  }
  return "";
}

const char* bucket_short(SizeBucket b) {
  switch (b) {
    case SizeBucket::kSmall:
      return "Sm";
    case SizeBucket::kMedium:
      return "Med";
    case SizeBucket::kLarge:
      return "Lrg";
    case SizeBucket::kOverbet:
      return "OB";
    case SizeBucket::kAllIn:
      return "AI";
    case SizeBucket::kNone:
      break;
  }
  return "";
}

}  // namespace

std::string_view size_grouping_name(SizeGrouping g) {
  static constexpr std::array<std::string_view, 3> kNames = {"all", "bucket", "simple"};
  return size_t(g) < kNames.size() ? kNames[size_t(g)] : "all";
}

std::optional<SizeGrouping> size_grouping_from_name(std::string_view s) {
  if (s == "all") return SizeGrouping::kAll;
  if (s == "bucket") return SizeGrouping::kBucket;
  if (s == "simple") return SizeGrouping::kSimple;
  return std::nullopt;
}

SizeBucket classify_size_bucket(const Action& a, const std::vector<double>& edges) {
  if (!is_aggressive(a.kind)) return SizeBucket::kNone;
  if (a.kind == ActionKind::kAllIn) return SizeBucket::kAllIn;
  const double e0 = edges.size() >= 1 ? edges[0] : 0.40;
  const double e1 = edges.size() >= 2 ? edges[1] : 0.80;
  const double e2 = edges.size() >= 3 ? edges[2] : 1.25;
  if (a.pot_fraction < e0) return SizeBucket::kSmall;
  if (a.pot_fraction <= e1) return SizeBucket::kMedium;
  if (a.pot_fraction <= e2) return SizeBucket::kLarge;
  return SizeBucket::kOverbet;
}

std::vector<ActionGroup> group_actions(const gs::api::ActionVec& actions, const ActionPalette& palette,
                                       BandOrder band_order, SizeGrouping grouping, const NumberFormat& format,
                                       const std::vector<double>& bucket_edges) {
  std::vector<ActionGroup> out;
  if (actions.empty()) return out;
  const std::vector<Rgb> colors = palette.colors(actions);
  const std::vector<int> order = band_permutation(actions, band_order);

  if (grouping == SizeGrouping::kAll) {
    out.reserve(order.size());
    for (const int ai : order) {
      ActionGroup g;
      g.id = ai;
      g.label = sized_action_label(actions[size_t(ai)], format);
      g.short_label = short_action(actions[size_t(ai)]);
      g.color = colors[size_t(ai)];
      g.actions = {ai};
      out.push_back(std::move(g));
    }
    return out;
  }

  const bool facing_bet = std::any_of(actions.begin(), actions.end(), [](const Action& a) {
    return a.kind == ActionKind::kFold || a.kind == ActionKind::kCall || a.kind == ActionKind::kRaise;
  });

  if (grouping == SizeGrouping::kSimple) {
    int agg_idx = -1;
    for (const int ai : order) {
      const Action& a = actions[size_t(ai)];
      if (is_aggressive(a.kind)) {
        if (agg_idx < 0) {
          ActionGroup g;
          g.id = ai;
          g.label = facing_bet ? "Raise" : "Bet";
          g.short_label = facing_bet ? "Raise" : "Bet";
          g.color = palette.color(PaletteKey::kBetLE80);
          g.actions = {ai};
          agg_idx = int(out.size());
          out.push_back(std::move(g));
        } else {
          out[size_t(agg_idx)].actions.push_back(ai);
        }
      } else {
        ActionGroup g;
        g.id = ai;
        g.label = sized_action_label(a, format);
        g.short_label = short_action(a);
        g.color = colors[size_t(ai)];
        g.actions = {ai};
        out.push_back(std::move(g));
      }
    }
    if (agg_idx >= 0 && out[size_t(agg_idx)].actions.size() == 1) {
      const int only = out[size_t(agg_idx)].actions.front();
      out[size_t(agg_idx)].color = colors[size_t(only)];
    }
    return out;
  }

  // SizeGrouping::kBucket: merge aggressive actions that share (bucket). Keep Check / Call / Fold separate.
  std::vector<SizeBucket> group_buckets;
  for (const int ai : order) {
    const Action& a = actions[size_t(ai)];
    if (!is_aggressive(a.kind)) {
      ActionGroup g;
      g.id = ai;
      g.label = sized_action_label(a, format);
      g.short_label = short_action(a);
      g.color = colors[size_t(ai)];
      g.actions = {ai};
      group_buckets.push_back(SizeBucket::kNone);
      out.push_back(std::move(g));
      continue;
    }
    const SizeBucket b = classify_size_bucket(a, bucket_edges);
    int found = -1;
    for (size_t gi = 0; gi < out.size(); ++gi) {
      if (group_buckets[gi] == b) {
        found = int(gi);
        break;
      }
    }
    if (found >= 0) {
      out[size_t(found)].actions.push_back(ai);
    } else {
      ActionGroup g;
      g.id = ai;
      const char* prefix = facing_bet ? "Raise " : "Bet ";
      const char* sprefix = facing_bet ? "R " : "B ";
      if (b == SizeBucket::kAllIn) {
        g.label = "All-in";
        g.short_label = "AI";
      } else {
        g.label = std::string(prefix) + bucket_name(b);
        g.short_label = std::string(sprefix) + bucket_short(b);
      }
      g.color = colors[size_t(ai)];
      g.actions = {ai};
      group_buckets.push_back(b);
      out.push_back(std::move(g));
    }
  }
  return out;
}

}  // namespace gs::app
