#include "app/plo_browser.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>

#include "app/cards.hpp"
#include "app/key_cards.hpp"
#include "app/pk_cards.hpp"
#include "app/live_seats.hpp"
#include "app/preflop.hpp"
#include "app/size_group.hpp"
#include "app/views.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

using gs::api::CategoryDef;
using gs::api::CategoryDefs;
using gs::api::HandSpace;
using gs::api::HandTableField;
using gs::api::HandTablePage;
using gs::api::HandTableQuery;
using gs::api::HandTableRow;
using gs::api::NodeView;
using gs::api::Street;

uint32_t binom52(int k) {
  if (k < 0 || k > 52) return 0;
  uint64_t r = 1;
  for (int i = 1; i <= k; ++i) r = r * uint64_t(52 - k + i) / uint64_t(i);
  return uint32_t(r);
}

const CategoryDefs& plo_category_defs() {
  static const CategoryDefs defs = gs::api::category_defs("plo/1");
  return defs;
}

const char* mode_label_str(ViewMode m) {
  switch (m) {
    case ViewMode::kStrategy:
      return "Strategy";
    case ViewMode::kStrategyEv:
      return "Strategy+EV";
    case ViewMode::kStrategyReact:
      return "Strategy+React";
    case ViewMode::kEv:
      return "EV";
    case ViewMode::kEquity:
      return "Equity";
    case ViewMode::kEqr:
      return "EQR";
    case ViewMode::kRange:
      return "Range";
    case ViewMode::kCompareEv:
      return "Compare";
  }
  return "";
}

std::string seat_display_name(const NodeView& node, int seat) {
  if (seat < 0 || size_t(seat) >= node.seats.size()) return "Seat";
  const auto& s = node.seats[size_t(seat)];
  if (s.id.empty() || s.id == s.role) return s.role.empty() ? "Seat" : s.role;
  if (s.role.empty()) return s.id;
  return s.role + " (" + s.id + ")";
}

void apply_cell_fill_plo(GridCell& c, CellFill fill_mode, double weight, bool allow_weight_fill) {
  c.fill_x = 0.0f;
  c.fill_y = 0.0f;
  c.fill_w = 1.0f;
  c.fill_h = 1.0f;
  c.fill = 1.0f;
  c.fill_alpha = 1.0f;
  if (!allow_weight_fill || c.state != CellState::kInRange) return;
  const double w = std::clamp(weight, 0.0, 1.0);
  switch (fill_mode) {
    case CellFill::kFull:
      break;
    case CellFill::kRangeHeight:
      c.fill_h = float(w);
      c.fill = c.fill_h;
      c.fill_y = 1.0f - c.fill_h;
      break;
    case CellFill::kOpacity:
      c.fill_alpha = 0.15f + 0.85f * float(w);
      break;
    case CellFill::kSquareSize: {
      const float s = float(std::sqrt(w));
      c.fill_w = s;
      c.fill_h = s;
      c.fill = s;
      c.fill_x = 0.5f * (1.0f - s);
      c.fill_y = 0.5f * (1.0f - s);
      break;
    }
    case CellFill::kBarWidth:
      c.fill_w = float(w);
      break;
  }
}

std::optional<double> row_value_for_mode(const HandTableRow& r, ViewMode mode, uint32_t avail, int compare_a,
                                         int compare_b, double total_reach) {
  switch (mode) {
    case ViewMode::kEv:
      if ((avail & uint32_t(HandTableField::kEv)) && std::isfinite(r.ev)) return r.ev;
      return std::nullopt;
    case ViewMode::kEquity:
      if ((avail & uint32_t(HandTableField::kEquity)) && std::isfinite(r.equity)) return r.equity;
      return std::nullopt;
    case ViewMode::kEqr:
      if ((avail & uint32_t(HandTableField::kEqr)) && std::isfinite(r.eqr)) return r.eqr;
      return std::nullopt;
    case ViewMode::kRange: {
      // plo_ui.md §4.2: Range mode shows yellow fill by mean weight (reach / combos or reach / hands).
      (void)total_reach;
      if (r.combos > 0) return std::clamp(r.reach / r.combos, 0.0, 1.0);
      if (r.hands > 0) return std::clamp(r.reach / double(r.hands), 0.0, 1.0);
      return 0.0;
    }
    case ViewMode::kCompareEv:
      if ((avail & uint32_t(HandTableField::kActionEv)) && compare_a >= 0 && compare_b >= 0 &&
          size_t(compare_a) < r.action_ev.size() && size_t(compare_b) < r.action_ev.size() &&
          std::isfinite(r.action_ev[size_t(compare_a)]) && std::isfinite(r.action_ev[size_t(compare_b)]))
        return r.action_ev[size_t(compare_a)] - r.action_ev[size_t(compare_b)];
      return std::nullopt;
    default:
      return std::nullopt;
  }
}

std::string format_bucket_text(int32_t bucket) {
  if (bucket < 0) return "mixed";
  return "≈ b" + NumberFormat::thousands(int64_t(bucket));
}

// Fill one GridCell and push its bands (if strategy mode) from a HandTableRow.
void populate_grid_cell(GridCell& c, std::vector<GridBand>& bands_out, int cell_idx, const HandTableRow& r,
                        const std::vector<ActionGroup>& groups, const GridOptions& o, bool actor_shown,
                        bool value_mode, const HeatScale& scale, uint32_t avail, double total_reach, double max_reach,
                        double pot, int compare_a, int compare_b, bool values_estimated, bool show_range_pct_corner) {
  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  c.state = CellState::kInRange;
  c.combos = r.reach;
  const CellFill fill_mode = o.effective_cell_fill();
  const bool allow_weight_fill =
      o.mode != ViewMode::kRange && (!value_mode || fill_mode != CellFill::kRangeHeight);
  double rel_w = 1.0;
  if (fill_mode == CellFill::kSquareSize || o.normalize_weights) {
    rel_w = max_reach > 0 ? r.reach / max_reach : 0.0;
  } else if (r.combos > 0) {
    rel_w = std::clamp(r.reach / r.combos, 0.0, 1.0);
  } else if (max_reach > 0) {
    rel_w = r.reach / max_reach;
  }
  apply_cell_fill_plo(c, fill_mode, rel_w, allow_weight_fill);
  c.background = grey;
  c.text_color = Rgb{1, 1, 1};

  if (value_mode) {
    const auto v = row_value_for_mode(r, o.mode, avail, compare_a, compare_b, total_reach);
    if (v) {
      c.background = scale.color(*v);
      if (o.mode == ViewMode::kEv && values_estimated) {
        c.uncertain = true;
        c.background = c.background.mix(grey, 0.35);
      }
      c.text_color = c.background.legible_text();
      if (o.mode == ViewMode::kEv)
        c.corner = (values_estimated ? "~" : "") + o.format.ev(*v, pot);
      else if (o.mode == ViewMode::kCompareEv)
        c.corner = signed_ev_text(o.format, *v, pot);
      else if (o.mode == ViewMode::kRange)
        c.corner = total_reach > 0 ? NumberFormat::percent(r.reach / total_reach, 1) : NumberFormat::fixed(r.reach, 0);
      else
        c.corner = NumberFormat::percent(*v, 0);
    } else if (o.mode == ViewMode::kEqr) {
      c.corner = "–";
    }
    return;
  }

  // Strategy modes.
  if (!actor_shown || r.freq.empty() || groups.empty()) {
    c.background = *Rgb::from_hex("#5A6B7D");
    c.text_color = c.background.legible_text();
    if (show_range_pct_corner && total_reach > 0) c.corner = NumberFormat::percent(r.reach / total_reach, 1);
    return;
  }
  double x = 0.0, best_area = -1.0;
  for (const auto& grp : groups) {
    double w = 0.0;
    for (const int ai : grp.actions)
      if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
    c.numbers +=
        (c.numbers.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(std::max(0.0, w), 2);
    if (w < o.min_band) {
      x += w;
      continue;
    }
    const float x0 = float(x);
    const float x1 = float(std::min(1.0, x + w));
    if (w > best_area) {
      best_area = w;
      c.text_color = grp.color.legible_text();
    }
    bands_out.push_back({cell_idx, grp.id, x0, x1, grp.color, 0.0f, 1.0f});
    x += w;
  }
  if (!bands_out.empty() && bands_out.back().cell == cell_idx) {
    const float right_x0 = bands_out.back().x0;
    for (size_t bi = bands_out.size(); bi-- > 0 && bands_out[bi].cell == cell_idx && bands_out[bi].x0 == right_x0;)
      bands_out[bi].x1 = 1.0f;
  }
  if (o.mode == ViewMode::kStrategyEv && (avail & uint32_t(HandTableField::kEv)) && std::isfinite(r.ev)) {
    c.uncertain = values_estimated;
    c.corner = (values_estimated ? "~" : "") + o.format.ev(r.ev, pot);
  } else if (show_range_pct_corner && total_reach > 0) {
    c.corner = NumberFormat::percent(r.reach / total_reach, 1);
  }
}

std::string short_draw_label(const CategoryDef& d) {
  if (d.key == "no_draw") return "No draw";
  if (d.key == "backdoor" || d.key == "backdoor_flush_draw") return "Backdoor";
  if (d.key == "gutshot") return "Gutshot";
  if (d.key == "open_ended") return "Open-ended";
  if (d.key == "wrap") return "Wrap";
  if (d.key == "flush_draw") return "Flush draw";
  if (d.key == "nut_flush_draw") return "Nut FD";
  if (d.key == "combo_draw") return "Combo";
  return d.label;
}

std::string format_key_chips(const HandTableRow& r, bool short_form) {
  const CategoryDefs& defs = plo_category_defs();
  std::vector<std::string> chips;
  if (r.made_category != 0xFF) {
    for (const auto& d : defs.made)
      if (d.id == int32_t(r.made_category)) {
        chips.push_back(d.label);
        break;
      }
  }
  if (r.draw_class > 0) {
    for (const auto& d : defs.draw_classes)
      if (d.id == int32_t(r.draw_class)) {
        chips.push_back(short_form ? short_draw_label(d) : d.label);
        break;
      }
  }
  // Draw flag bits: bit 7 = nuts, bit 6 = nut_flush_blocker (plo_taxonomy.hpp).
  if ((r.draw_flags & (1u << 7)) != 0) chips.push_back("Nuts");
  if ((r.draw_flags & (1u << 6)) != 0) chips.push_back(short_form ? "NF blocker" : "Nut flush blocker");
  std::string out;
  const size_t limit = short_form ? std::min<size_t>(chips.size(), 3u) : chips.size();
  for (size_t i = 0; i < limit; ++i) {
    if (i > 0) out += " · ";
    out += chips[i];
  }
  return out;
}

bool valid_action_sort_key(const std::string& sk, const NodeView& node, int seat) {
  auto check_idx = [&](std::string_view pfx) {
    if (seat != node.header.actor || node.header.actions.empty()) return false;
    const std::string_view rest = std::string_view(sk).substr(pfx.size());
    if (rest.empty()) return false;
    size_t idx = 0;
    for (char c : rest) {
      if (c < '0' || c > '9') return false;
      idx = idx * 10 + size_t(c - '0');
    }
    return idx < node.header.actions.size();
  };
  if (sk.starts_with("freq:")) return check_idx("freq:");
  if (sk.starts_with("action_ev:")) return check_idx("action_ev:");
  if (sk.starts_with("action_reach:")) return check_idx("action_reach:");
  return true;
}

std::string csv_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (char c : s) {
    if (c == '"') out.push_back('"');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

}  // namespace

// ---- Hand space & Omaha detection --------------------------------------------------------------------------

int hand_cards_for_variant(std::string_view variant) {
  if (variant == "plo4") return 4;
  if (variant == "plo5") return 5;
  if (variant == "plo6") return 6;
  return 2;
}

HandSpace hand_space_for_spot(std::string_view spot_or_doc_json) {
  HandSpace hs;
  hs.variant = spot_or_doc_json.empty() ? std::string("nlhe") : spot_variant(spot_or_doc_json);
  hs.cards = hand_cards_for_variant(hs.variant);
  hs.count = binom52(hs.cards);
  hs.order = hs.cards > 2 ? "colex" : "combo";
  return hs;
}

bool is_omaha_node(const HandSpace& hs, const gs::api::Capabilities* caps) {
  if (hs.cards > 2) return true;
  if (hs.cards <= 0 && caps && caps->hand_tables) {
    for (const auto& v : caps->variants)
      if (hand_cards_for_variant(v) > 2) return true;
  }
  return false;
}

bool show_bucket_column(const gs::api::Capabilities* caps, const NodeView& node) {
  return caps != nullptr && caps->card_abstraction && node.flags.abstracted;
}

std::string plo_node_lock_disabled_reason(const gs::api::Capabilities* caps, const NodeView& node) {
  if (node.flags.abstracted) return "Read-only: card-bucket (postflop) nodes of a blueprint cannot be locked.";
  if (!caps || !caps->node_locking) return "This engine does not support node locks.";
  return "";
}

std::string plo_runouts_disabled_reason(const gs::api::Capabilities* caps, const NodeView& node) {
  if (!caps || !caps->runouts) return "This engine does not support runouts.";
  if (!node.flags.runouts) return "Runouts are not available at this node.";
  return "";
}

// ---- Layouts, chains & breadcrumbs -------------------------------------------------------------------------

bool plo_layout_available(PloHandLayout layout, const NodeView& node) {
  // Key cards: at preflop every card is held by about the same share of the range (pl7e.md §2).
  if (layout == PloHandLayout::kMadeDraw || layout == PloHandLayout::kKeyCards) return postflop_node(node);
  return true;
}

std::vector<PloChainPreset> plo_chain_presets(const NodeView& node, const gs::api::Capabilities* caps,
                                              bool has_custom_groups) {
  std::vector<PloChainPreset> out;
  const bool postflop = postflop_node(node);
  const bool bucketed = show_bucket_column(caps, node);
  if (!postflop) {
    out.push_back({"pf.pairs_suits_top2_iso", "Pairs › Suits › Top two › Class", {"pair", "suits", "top2s", "iso"}});
    out.push_back({"pf.top2_suits_iso", "Top two › Suits › Class", {"top2s", "suits", "iso"}});
    out.push_back({"pf.suits_pairs_iso", "Suits › Pairs › Class", {"suits", "pair", "iso"}});
    return out;
  }
  if (node.header.street == Street::kRiver) {
    out.push_back({"rv.made_hand", "Made › Hand", {"made", "iso_board"}});
    out.push_back({"rv.made_iso_hand", "Made › Preflop class › Hand", {"made", "iso", "iso_board"}});
    out.push_back({"rv.eq_made_hand", "Equity bucket › Made › Hand", {"eq:25,50,75", "made", "iso_board"}});
    if (has_custom_groups) out.push_back({"rv.custom_hand", "Custom groups › Hand", {"custom1", "iso_board"}});
    if (bucketed) out.push_back({"bp.bucket_hand", "Bucket › Hand", {"bucket", "iso_board"}});
    return out;
  }
  out.push_back({"post.made_draw_hand", "Made › Draw › Hand", {"made", "draw", "iso_board"}});
  out.push_back({"post.draw_made_hand", "Draw › Made › Hand", {"draw", "made", "iso_board"}});
  out.push_back({"post.made_draw_iso_hand", "Made › Draw › Preflop class › Hand", {"made", "draw", "iso", "iso_board"}});
  out.push_back({"post.eq_made_hand", "Equity bucket › Made › Hand", {"eq:25,50,75", "made", "iso_board"}});
  if (has_custom_groups) out.push_back({"post.custom_hand", "Custom groups › Hand", {"custom1", "iso_board"}});
  if (bucketed) out.push_back({"bp.bucket_hand", "Bucket › Hand", {"bucket", "iso_board"}});
  return out;
}

std::vector<std::string> default_plo_chain(const NodeView& node, const gs::api::Capabilities* caps) {
  const auto presets = plo_chain_presets(node, caps, false);
  return presets.empty() ? std::vector<std::string>{"hand"} : presets.front().chain;
}

std::vector<std::string> drill_chain_for(PloHandLayout from_layout, bool is_postflop, Street street) {
  if (from_layout == PloHandLayout::kTopTwo) {
    if (!is_postflop) return {"suits", "iso"};
    if (street == Street::kRiver) return {"made", "iso_board"};
    return {"made", "iso_board"};
  }
  if (from_layout == PloHandLayout::kMadeDraw) {
    return {"iso_board"};
  }
  if (from_layout == PloHandLayout::kKeyCards) {
    if (!is_postflop) return {"iso"};
    return {"made", "iso_board"};
  }
  return is_postflop ? std::vector<std::string>{"iso_board"} : std::vector<std::string>{"iso"};
}

std::string group_key_label(std::string_view key) {
  if (key == "pair") return "Pairs";
  if (key == "suits") return "Suits";
  if (key == "top2" || key == "top2s") return "Top two";
  if (key == "high") return "High card";
  if (key == "iso") return "Class";
  if (key == "made") return "Made";
  if (key == "draw") return "Draw";
  if (key == "iso_board" || key == "hand") return "Hand";
  if (key == "bucket") return "Bucket";
  if (key == "custom" || key == "custom1") return "Custom";
  if (key == "holds") return "Key card";
  if (key.starts_with("eq:")) return "Equity bucket";
  if (key.starts_with("ev:")) return "EV bucket";
  return std::string(key);
}

std::string format_chain_label(const std::vector<std::string>& chain) {
  std::string out;
  for (size_t i = 0; i < chain.size(); ++i) {
    if (i > 0) out += " › ";
    out += group_key_label(chain[i]);
  }
  return out;
}

uint32_t plo_table_fields(ViewMode mode, bool show_bucket) {
  uint32_t f = uint32_t(HandTableField::kFreq);
  switch (mode) {
    case ViewMode::kStrategy:
      f |= uint32_t(HandTableField::kEv);
      break;
    case ViewMode::kStrategyEv:
      f |= uint32_t(HandTableField::kEv) | uint32_t(HandTableField::kActionEv);
      break;
    case ViewMode::kEv:
      f |= uint32_t(HandTableField::kEv);
      break;
    case ViewMode::kEquity:
      f |= uint32_t(HandTableField::kEquity);
      break;
    case ViewMode::kEqr:
      f |= uint32_t(HandTableField::kEv) | uint32_t(HandTableField::kEquity) | uint32_t(HandTableField::kEqr);
      break;
    case ViewMode::kRange:
      break;
    case ViewMode::kCompareEv:
      f |= uint32_t(HandTableField::kEv) | uint32_t(HandTableField::kActionEv);
      break;
    case ViewMode::kStrategyReact:
      f |= uint32_t(HandTableField::kEv);
      break;
  }
  if (show_bucket) f |= uint32_t(HandTableField::kBucket);
  return f;
}

std::string format_within_segment(std::string_view segment) {
  const size_t colon = segment.find(':');
  if (colon == std::string_view::npos) return std::string(segment);
  const std::string_view kind = segment.substr(0, colon);
  const std::string_view val = segment.substr(colon + 1);
  if (kind == "top2s") {
    if (val.size() == 3 && val[2] == 's') return std::string(val.substr(0, 2)) + ", top card suited";
    if (val.size() == 3 && val[2] == 'o') return std::string(val.substr(0, 2)) + ", top card unsuited";
    return std::string(val);
  }
  if (kind == "made") {
    const auto& defs = plo_category_defs().made;
    for (const auto& d : defs)
      if (d.key == val) return d.label;
  }
  if (kind == "draw") {
    const auto& defs = plo_category_defs().draw_classes;
    for (const auto& d : defs)
      if (d.key == val) return d.label;
  }
  if (kind == "flag") {
    const auto& defs = plo_category_defs().draw_flags;
    for (const auto& d : defs)
      if (d.key == val) return d.label;
  }
  if (kind == "bucket") return "Bucket " + std::string(val);
  if (kind == "holds") {
    if (const auto card = key_card_of_key(segment)) return "Holding " + card_face(*card);
  }
  if (kind == "pair") {
    if (val == "no_pair") return "No pair";
    if (val == "one_pair") return "One pair";
    if (val == "two_pair") return "Two pair";
    if (val == "trips") return "Trips";
    if (val == "quads") return "Quads";
  }
  if (kind == "suits") {
    if (val == "double_suited") return "Double-suited";
    if (val == "single_suited") return "Single-suited";
    if (val == "rainbow") return "Rainbow";
    if (val == "three_suited") return "Three-suited";
    if (val == "monotone") return "Monotone";
    if (val == "triple_suited") return "Triple-suited";
  }
  return std::string(val);
}

std::vector<PloCrumb> build_breadcrumb(const std::string& root_within) {
  std::vector<PloCrumb> out;
  out.push_back({"", "All"});
  if (root_within.empty()) return out;
  std::string accum;
  size_t pos = 0;
  while (pos < root_within.size()) {
    const size_t slash = root_within.find('/', pos);
    const std::string_view seg =
        slash == std::string::npos ? std::string_view(root_within).substr(pos)
                                   : std::string_view(root_within).substr(pos, slash - pos);
    if (!seg.empty()) {
      if (!accum.empty()) accum += '/';
      accum += std::string(seg);
      out.push_back({accum, format_within_segment(seg)});
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return out;
}

std::string parent_within(const std::string& root_within) {
  const size_t slash = root_within.rfind('/');
  return slash == std::string::npos ? "" : root_within.substr(0, slash);
}

// ---- HandClassTable display formatting ---------------------------------------------------------------------

std::vector<PloActionColumn> plo_action_columns(const NodeView& node, const GridOptions& options) {
  std::vector<PloActionColumn> out;
  if (node.header.actions.empty()) return out;
  const auto groups = group_actions(node.header.actions, options.palette, options.band_order, options.size_grouping,
                                    options.format, options.bucket_edges);
  out.reserve(groups.size());
  for (const auto& g : groups) {
    PloActionColumn c;
    c.action = g.id;
    c.label = g.label;
    c.short_label = g.short_label;
    c.color = g.color;
    c.ink = g.color.legible_text();
    c.group_actions = g.actions;
    out.push_back(std::move(c));
  }
  return out;
}

PloTableRowDisplay format_plo_table_row(const HandTableVisibleRow& vr, const NodeView& node, const GridOptions& options,
                                        const ActionFilter& action_filter, const HeatScale& heat_scale,
                                        double total_reach, bool show_bucket, bool values_estimated,
                                        uint32_t available_fields) {
  PloTableRowDisplay d;
  d.depth = vr.depth;
  d.loaded = vr.loaded && vr.row != nullptr;
  d.expandable = vr.expandable;
  d.expanded = vr.expanded;
  if (!d.loaded) {
    d.label = "…";
    d.description = "Loading row";
    return d;
  }
  const HandTableRow& r = *vr.row;
  d.key = r.key;
  d.label = r.label;
  const double pct = total_reach > 0 ? r.reach / total_reach : 0.0;
  d.range_pct = NumberFormat::percent(pct, 1);
  d.hands_text = NumberFormat::thousands(int64_t(r.hands));
  if (options.effective_cell_fill() == CellFill::kBarWidth)
    d.bar_width = float(std::clamp(pct * 4.0, 0.08, 1.0));
  else
    d.bar_width = 1.0f;

  const auto groups = group_actions(node.header.actions, options.palette, options.band_order, options.size_grouping,
                                    options.format, options.bucket_edges);
  const double pot = double(node.header.pot);
  const bool value_mode = shows_heat_map(options.mode);
  const auto [ca, cb] =
      options.mode == ViewMode::kCompareEv ? resolve_compare_actions(node, options) : std::pair<int, int>{-1, -1};

  auto in_filter = [&](int a) {
    return std::find(action_filter.begin(), action_filter.end(), a) != action_filter.end();
  };
  auto group_in_filter = [&](const ActionGroup& grp) {
    if (action_filter.empty()) return true;
    for (const int ai : grp.actions)
      if (in_filter(ai)) return true;
    return false;
  };

  // Always populate per-action frequency columns (even in heat/value modes) so HandClassTable & TSV keep them.
  if (!r.freq.empty() && !groups.empty()) {
    for (const auto& grp : groups) {
      double w = 0.0;
      for (const int ai : grp.actions)
        if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
      d.action_freqs.push_back(NumberFormat::fixed(w * 100.0, 0));
    }
  } else {
    for (size_t i = 0; i < groups.size(); ++i) d.action_freqs.push_back("–");
  }

  if (value_mode) {
    d.heat = true;
    const auto v = row_value_for_mode(r, options.mode, available_fields, ca, cb, total_reach);
    if (v) {
      d.heat_color = heat_scale.color(*v);
      if (options.mode == ViewMode::kEv && values_estimated)
        d.heat_color = d.heat_color.mix(*Rgb::from_hex("#3A3A3A"), 0.35);
      d.heat_ink = d.heat_color.legible_text();
      if (options.mode == ViewMode::kEv)
        d.heat_text = (values_estimated ? "~" : "") + options.format.ev(*v, pot);
      else if (options.mode == ViewMode::kCompareEv)
        d.heat_text = signed_ev_text(options.format, *v, pot);
      else if (options.mode == ViewMode::kRange)
        d.heat_text = NumberFormat::percent(*v, 0);
      else
        d.heat_text = NumberFormat::percent(*v, 0);
    } else {
      d.heat_color = *Rgb::from_hex("#3A3A3A");
      d.heat_ink = Rgb{1, 1, 1};
      d.heat_text = "–";
    }
  } else if (!r.freq.empty() && !groups.empty()) {
    double x = 0.0;
    for (const auto& grp : groups) {
      double w = 0.0;
      for (const int ai : grp.actions)
        if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
      if (w >= options.min_band) {
        const float x0 = float(x);
        const float x1 = float(std::min(1.0, x + w));
        const Rgb col = group_in_filter(grp) ? grp.color : grp.color.mix(*Rgb::from_hex("#3A3A3A"), 0.75);
        d.bands.push_back({0, grp.id, x0, x1, col, 0.0f, 1.0f});
      }
      x += w;
    }
    if (!d.bands.empty()) d.bands.back().x1 = 1.0f;
  }

  if ((available_fields & uint32_t(HandTableField::kEv)) && std::isfinite(r.ev))
    d.ev_text = (values_estimated ? "~" : "") + options.format.ev(r.ev, pot);
  if ((available_fields & uint32_t(HandTableField::kEquity)) && std::isfinite(r.equity))
    d.eq_text = NumberFormat::percent(r.equity, 0);
  if ((available_fields & uint32_t(HandTableField::kEqr)) && std::isfinite(r.eqr))
    d.eqr_text = NumberFormat::percent(r.eqr, 0);
  if (show_bucket) d.bucket_text = format_bucket_text(r.bucket);

  // Accessible row description (plo_ui.md §4.3).
  d.description = r.label + ", " + d.range_pct + " of range";
  if (!r.freq.empty() && !groups.empty()) {
    for (size_t i = 0; i < groups.size(); ++i) {
      double w = 0.0;
      for (const int ai : groups[i].actions)
        if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
      d.description += ", " + groups[i].label + " " + NumberFormat::percent(w, 0);
    }
  }
  if (!d.ev_text.empty()) d.description += ", EV " + d.ev_text;
  if (!d.bucket_text.empty()) d.description += ", bucket " + d.bucket_text;
  return d;
}

std::string format_plo_totals(const std::optional<HandTableRow>& totals, bool has_filter) {
  if (!totals) return "";
  const std::string n = NumberFormat::thousands(int64_t(totals->hands));
  return n + " " + (totals->hands == 1 ? "hand" : "hands") + (has_filter ? " matching filter" : " at this node");
}

// ---- Top two (13x13) grid feed -----------------------------------------------------------------------------

HandTableQuery top2s_query(const std::string& path, int seat, const std::string& filter, uint32_t fields,
                           uint64_t epoch) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {"top2s"};
  q.filter = filter;
  q.sort_key = "label";
  q.descending = false;
  q.offset = 0;
  q.limit = 169;
  q.fields = fields;
  q.epoch = epoch;
  return q;
}

GridModel build_top2s_grid(const NodeView& node, const HandTablePage& page, const GridOptions& o, int seat) {
  GridModel g;
  if (node.seats.empty()) return g;
  if (seat < 0 || size_t(seat) >= node.seats.size()) seat = node.header.actor >= 0 ? node.header.actor : 0;
  g.seat = seat;
  g.iteration = node.iteration;
  g.columns = kGridSize;
  g.cells.resize(kNumClasses);
  g.cell_keys.resize(kNumClasses);
  g.cell_tips.resize(kNumClasses);
  g.actor_shown =
      node.header.actor == seat && !node.header.actions.empty() && (page.available & uint32_t(HandTableField::kFreq));

  static constexpr char kRankChars[13] = {'A', 'K', 'Q', 'J', 'T', '9', '8', '7', '6', '5', '4', '3', '2'};
  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  for (int row = 0; row < 13; ++row) {
    for (int col = 0; col < 13; ++col) {
      const int k = row * 13 + col;
      GridCell& c = g.cells[size_t(k)];
      c.cls = k;
      c.state = CellState::kNotInRange;
      c.light_backdrop = (row == col);
      c.background = grey;
      c.text_color = Rgb{1, 1, 1};
      const int hi = std::min(row, col);
      const int lo = std::max(row, col);
      std::string pair_txt;
      pair_txt += kRankChars[hi];
      pair_txt += kRankChars[lo];
      c.label = pair_txt;  // "AK" in both halves (plo_ui.md §4.4; never hold'em "AKs" on the face)
      if (row == col) {
        g.cell_keys[size_t(k)] = "top2s:" + pair_txt;
        g.cell_tips[size_t(k)] = pair_txt;
      } else if (row < col) {
        g.cell_keys[size_t(k)] = "top2s:" + pair_txt + "s";
        g.cell_tips[size_t(k)] = pair_txt + ", top card suited";
      } else {
        g.cell_keys[size_t(k)] = "top2s:" + pair_txt + "o";
        g.cell_tips[size_t(k)] = pair_txt + ", top card unsuited";
      }
    }
  }

  const auto groups = group_actions(node.header.actions, o.palette, o.band_order, o.size_grouping, o.format,
                                    o.bucket_edges);
  const double pot = double(node.header.pot);
  const bool value_mode = shows_heat_map(o.mode);
  const auto [ca, cb] =
      o.mode == ViewMode::kCompareEv ? resolve_compare_actions(node, o) : std::pair<int, int>{-1, -1};
  g.compare_a = ca;
  g.compare_b = cb;
  if (g.actor_shown && !value_mode)
    for (const auto& grp : groups)
      g.numbers_sample +=
          (g.numbers_sample.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(0.0, 2);

  double total_reach = page.totals.reach;
  double max_reach = 0.0;
  for (const auto& r : page.rows) max_reach = std::max(max_reach, r.reach);
  if (!(total_reach > 0)) {
    for (const auto& r : page.rows) total_reach += r.reach;
  }
  g.combos = total_reach;

  HeatScale scale;
  if (value_mode) {
    if (o.scale_override) {
      scale = *o.scale_override;
    } else {
      std::vector<double> vals;
      for (const auto& r : page.rows) {
        if (r.hands == 0 || !(r.reach > 0)) continue;
        if (auto v = row_value_for_mode(r, o.mode, page.available, ca, cb, total_reach)) vals.push_back(*v);
      }
      const double range_ev =
          (page.available & uint32_t(HandTableField::kEv)) && std::isfinite(page.totals.ev) ? page.totals.ev : 0.0;
      scale = value_heat_scale(o.mode, vals, range_ev, pot, o.palette.heat);
    }
  }

  g.bands.reserve(page.rows.size() * std::max<size_t>(1, groups.size()));
  for (const auto& r : page.rows) {
    if (r.order >= uint64_t(kNumClasses) || r.hands == 0 || !(r.reach > 0)) continue;
    const int k = int(r.order);
    GridCell& c = g.cells[size_t(k)];
    if (!r.key.empty()) g.cell_keys[size_t(k)] = r.key;
    populate_grid_cell(c, g.bands, k, r, groups, o, g.actor_shown, value_mode, scale, page.available, total_reach,
                       max_reach, pot, ca, cb, node.values_estimated, true);
  }

  g.actions = action_chips(node, o);
  const std::string who = seat_display_name(node, seat);
  std::string mtitle = mode_label_str(o.mode);
  if (o.mode == ViewMode::kCompareEv && ca >= 0 && cb >= 0 && size_t(ca) < node.header.actions.size() &&
      size_t(cb) < node.header.actions.size()) {
    mtitle += " (" + short_action(node.header.actions[size_t(ca)]) + " − " +
              short_action(node.header.actions[size_t(cb)]) + ")";
  }
  g.title = who + (g.actor_shown ? " to act" : "") + "   " + mtitle + "   " +
            NumberFormat::thousands(int64_t(page.totals.hands)) + " " + hand_noun(true, page.totals.hands != 1);
  return g;
}

// ---- Made x draw (category) grid feed ----------------------------------------------------------------------

HandTableQuery made_draw_query(const std::string& path, int seat, const std::string& filter, uint32_t fields,
                               uint64_t epoch) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {"made", "draw"};
  q.flatten = true;
  q.filter = filter;
  q.sort_key = "label";
  q.descending = false;
  q.offset = 0;
  q.limit = 256;
  q.fields = fields;
  q.epoch = epoch;
  return q;
}

GridModel build_made_draw_grid(const NodeView& node, const HandTablePage& page, const GridOptions& o, int seat) {
  GridModel g;
  if (node.seats.empty() || !postflop_node(node)) return g;
  if (seat < 0 || size_t(seat) >= node.seats.size()) seat = node.header.actor >= 0 ? node.header.actor : 0;
  g.seat = seat;
  g.iteration = node.iteration;
  g.actor_shown =
      node.header.actor == seat && !node.header.actions.empty() && (page.available & uint32_t(HandTableField::kFreq));
  g.actions = action_chips(node, o);

  const CategoryDefs& defs = plo_category_defs();
  const bool is_river = node.header.street == Street::kRiver;

  // Map (made_id, draw_id) -> HandTableRow* (on river, draw_id collapses to 0).
  std::set<int> present_made;
  std::set<int> present_draw;
  std::map<std::pair<int, int>, const HandTableRow*> lookup;
  double total_reach = page.totals.reach;
  double max_reach = 0.0;
  for (const auto& r : page.rows) {
    if (r.hands == 0 || !(r.reach > 0)) continue;
    const int made_id = int(r.order >> 32);
    const int draw_id = is_river ? 0 : int(r.order & 0xFFFFFFFFull);
    present_made.insert(made_id);
    present_draw.insert(draw_id);
    lookup[{made_id, draw_id}] = &r;
    max_reach = std::max(max_reach, r.reach);
  }
  if (!(total_reach > 0)) {
    for (const auto& r : page.rows) total_reach += r.reach;
  }
  g.combos = total_reach;

  if (present_made.empty()) return g;

  // Order made rows by CategoryDef::order descending (strongest at top).
  std::vector<int> made_order(present_made.begin(), present_made.end());
  auto made_rank = [&](int id) -> int {
    for (const auto& d : defs.made)
      if (d.id == id) return d.order;
    return id;
  };
  std::sort(made_order.begin(), made_order.end(), [&](int a, int b) { return made_rank(a) > made_rank(b); });

  // Order draw columns by CategoryDef::order ascending (weakest/no-draw left to combo right); river: 1 column.
  std::vector<int> draw_order;
  if (is_river) {
    draw_order = {0};
  } else {
    draw_order.assign(present_draw.begin(), present_draw.end());
    auto draw_rank = [&](int id) -> int {
      for (const auto& d : defs.draw_classes)
        if (d.id == id) return d.order;
      return id;
    };
    std::sort(draw_order.begin(), draw_order.end(), [&](int a, int b) { return draw_rank(a) < draw_rank(b); });
  }

  // Axis labels from category_defs("plo/1").
  g.row_labels.reserve(made_order.size());
  for (const int id : made_order) {
    std::string lbl = "Made " + std::to_string(id);
    for (const auto& d : defs.made)
      if (d.id == id) {
        lbl = d.label;
        break;
      }
    g.row_labels.push_back(std::move(lbl));
  }
  g.col_labels.reserve(draw_order.size());
  if (is_river) {
    g.col_labels.push_back("No draws on the river");
  } else {
    for (const int id : draw_order) {
      std::string lbl = "Draw " + std::to_string(id);
      for (const auto& d : defs.draw_classes)
        if (d.id == id) {
          lbl = short_draw_label(d);
          break;
        }
      g.col_labels.push_back(std::move(lbl));
    }
  }

  const size_t R = made_order.size();
  const size_t C = draw_order.size();
  g.columns = int(C);
  g.cells.resize(R * C);
  g.cell_keys.resize(R * C);
  g.cell_tips.resize(R * C);

  const auto groups = group_actions(node.header.actions, o.palette, o.band_order, o.size_grouping, o.format,
                                    o.bucket_edges);
  const double pot = double(node.header.pot);
  const bool value_mode = shows_heat_map(o.mode);
  const auto [ca, cb] =
      o.mode == ViewMode::kCompareEv ? resolve_compare_actions(node, o) : std::pair<int, int>{-1, -1};
  g.compare_a = ca;
  g.compare_b = cb;
  if (g.actor_shown && !value_mode)
    for (const auto& grp : groups)
      g.numbers_sample +=
          (g.numbers_sample.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(0.0, 2);

  HeatScale scale;
  if (value_mode) {
    if (o.scale_override) {
      scale = *o.scale_override;
    } else {
      std::vector<double> vals;
      for (const auto& r : page.rows) {
        if (r.hands == 0 || !(r.reach > 0)) continue;
        if (auto v = row_value_for_mode(r, o.mode, page.available, ca, cb, total_reach)) vals.push_back(*v);
      }
      const double range_ev =
          (page.available & uint32_t(HandTableField::kEv)) && std::isfinite(page.totals.ev) ? page.totals.ev : 0.0;
      scale = value_heat_scale(o.mode, vals, range_ev, pot, o.palette.heat);
    }
  }

  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  for (size_t ri = 0; ri < R; ++ri) {
    for (size_t ci = 0; ci < C; ++ci) {
      const size_t idx = ri * C + ci;
      GridCell& c = g.cells[idx];
      c.cls = int(idx);
      const auto it = lookup.find({made_order[ri], draw_order[ci]});
      if (it == lookup.end()) {
        // Empty (made, draw) pair: hatched on GridColors.blocked (plo_ui.md §4.5).
        c.state = CellState::kBlocked;
        c.label = "";
        c.background = grey;
        c.text_color = Rgb{1, 1, 1};
        g.cell_tips[idx] = g.row_labels[ri] + " · " + g.col_labels[ci];
        continue;
      }
      const HandTableRow& r = *it->second;
      c.label = total_reach > 0 ? NumberFormat::percent(r.reach / total_reach, 1) : "";
      g.cell_keys[idx] = r.key;
      g.cell_tips[idx] = g.row_labels[ri] + (is_river ? "" : " · " + g.col_labels[ci]) + " (" +
                         NumberFormat::thousands(int64_t(r.hands)) + " " + hand_noun(true, r.hands != 1) + ")";
      populate_grid_cell(c, g.bands, int(idx), r, groups, o, g.actor_shown, value_mode, scale, page.available,
                         total_reach, max_reach, pot, ca, cb, node.values_estimated, false);
    }
  }

  const std::string who = seat_display_name(node, seat);
  g.title = who + (g.actor_shown ? " to act" : "") + "   Made × draw   " +
            NumberFormat::thousands(int64_t(page.totals.hands)) + " " + hand_noun(true, page.totals.hands != 1);
  return g;
}

// ---- Paged Hands tab & hover tiles -------------------------------------------------------------------------

HandTableQuery plo_hands_query(const std::string& path, int seat, const std::string& within, const std::string& filter,
                               const std::string& sort_key, bool descending, uint32_t offset, uint32_t limit,
                               uint32_t fields, uint64_t epoch) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {};  // empty = one row per hand
  q.within = within;
  q.filter = filter;
  q.sort_key = sort_key.empty() ? "reach" : sort_key;
  q.descending = descending;
  q.offset = offset;
  q.limit = std::clamp<uint32_t>(limit, 1, 5000);
  q.fields = fields;
  q.epoch = epoch;
  return q;
}

std::vector<int> parse_hand_cards(std::string_view hand_text) {
  std::vector<int> out;
  // Strip optional " ×N" multiplicity suffix if present.
  const size_t sp = hand_text.find(' ');
  if (sp != std::string_view::npos) hand_text = hand_text.substr(0, sp);
  if (hand_text.empty() || (hand_text.size() % 2) != 0) return {};
  for (size_t i = 0; i < hand_text.size(); i += 2) {
    const auto c = parse_card(hand_text.substr(i, 2));
    if (!c) return {};
    out.push_back(*c);
  }
  return out;
}

PloHandsPage build_plo_hands_table(const NodeView& node, const HandTablePage& page, const std::string& group_label,
                                   const GridOptions& o, int seat, uint32_t offset, uint32_t limit, bool show_bucket) {
  PloHandsPage hp;
  hp.title = group_label.empty() ? "All hands" : group_label;
  hp.total_hands = page.total_rows;
  hp.offset = offset;
  hp.limit = limit;
  hp.show_bucket = show_bucket;
  if (show_bucket) hp.bucket_note = "Hands in a bucket share a strategy (≈)";

  ComboTable& t = hp.table;
  t.matrix.fill(-1);  // hide 4x4 suit matrix for K > 2 hands (plo_ui.md §4.6)
  t.title = hp.title;

  if (node.seats.empty() || page.rows.empty()) {
    t.empty_text = "Hover or click a group in the hand view";
    return hp;
  }
  if (seat < 0 || size_t(seat) >= node.seats.size()) seat = node.header.actor >= 0 ? node.header.actor : 0;
  const bool actor_shown =
      node.header.actor == seat && !node.header.actions.empty() && (page.available & uint32_t(HandTableField::kFreq));
  const auto groups = group_actions(node.header.actions, o.palette, o.band_order, o.size_grouping, o.format,
                                    o.bucket_edges);
  const double pot = double(node.header.pot);
  const bool has_ev = (page.available & uint32_t(HandTableField::kEv)) != 0;
  const bool has_aev = actor_shown && (page.available & uint32_t(HandTableField::kActionEv)) != 0;
  const bool has_eq = (page.available & uint32_t(HandTableField::kEquity)) != 0;
  const bool has_eqr = (page.available & uint32_t(HandTableField::kEqr)) != 0;
  const bool has_feat = (page.available & uint32_t(HandTableField::kFeatures)) != 0;
  const bool has_nut = (page.available & uint32_t(HandTableField::kNutRank)) != 0;
  const bool has_outs = (page.available & uint32_t(HandTableField::kStraightOuts)) != 0;

  if (actor_shown) {
    for (const auto& grp : groups) {
      t.columns.push_back(grp.short_label);
      t.order.push_back(grp.id);
    }
  }
  if (has_ev) t.columns.push_back("EV");
  if (has_aev) {
    for (const auto& grp : groups) t.columns.push_back("EV·" + grp.short_label);
  }
  if (has_eq) t.columns.push_back("Eq");
  if (has_eqr) t.columns.push_back("EQR");
  t.columns.push_back("Weight");
  if (has_feat) t.columns.push_back("Key");
  if (has_nut) t.columns.push_back("Nut rank");
  if (has_outs) t.columns.push_back("Outs");
  if (show_bucket) t.columns.push_back("Bucket");

  auto fill_row = [&](const HandTableRow& r, int source_idx, const std::string& override_name) -> ComboTable::Row {
    ComboTable::Row cr;
    cr.combo = source_idx;
    cr.source = source_idx;
    cr.name = override_name.empty() ? r.label : override_name;
    cr.state = 0;
    cr.weight = r.reach;
    cr.has_ev = has_ev && std::isfinite(r.ev);
    cr.ev = cr.has_ev ? r.ev : 0.0;
    if (actor_shown) {
      if (!r.freq.empty()) {
        double x = 0.0;
        for (const auto& grp : groups) {
          double w = 0.0;
          for (const int ai : grp.actions)
            if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
          cr.values.push_back(NumberFormat::percent(w, 1));
          if (w >= o.min_band) {
            cr.bands.push_back({0, grp.id, float(x), float(std::min(1.0, x + w)), grp.color, 0.0f, 1.0f});
          }
          x += w;
        }
        if (!cr.bands.empty()) cr.bands.back().x1 = 1.0f;
      } else {
        for (size_t gi = 0; gi < groups.size(); ++gi) cr.values.push_back("–");
      }
    }
    if (has_ev) cr.values.push_back(std::isfinite(r.ev) ? (node.values_estimated ? "~" : "") + o.format.ev(r.ev, pot) : "–");
    if (has_aev) {
      for (const auto& grp : groups) {
        double num = 0.0, den = 0.0;
        for (const int ai : grp.actions) {
          if (size_t(ai) < r.action_ev.size() && size_t(ai) < r.freq.size() && std::isfinite(r.action_ev[size_t(ai)])) {
            const double w = std::max(0.0, r.freq[size_t(ai)]);
            num += w * r.action_ev[size_t(ai)];
            den += w;
          }
        }
        cr.values.push_back(den > 0 ? o.format.ev(num / den, pot) : "–");
      }
    }
    if (has_eq) cr.values.push_back(std::isfinite(r.equity) ? NumberFormat::percent(r.equity, 1) : "–");
    if (has_eqr) cr.values.push_back(std::isfinite(r.eqr) ? NumberFormat::percent(r.eqr, 0) : "–");
    cr.values.push_back(NumberFormat::fixed(r.reach, 2));
    if (has_feat) {
      const std::string kc = format_key_chips(r, true);
      cr.values.push_back(kc.empty() ? "–" : kc);
    }
    if (has_nut) cr.values.push_back(r.nut_rank >= 0 ? std::to_string(r.nut_rank) : "–");
    if (has_outs) cr.values.push_back(r.straight_outs >= 0 ? std::to_string(r.straight_outs) : "–");
    if (show_bucket) cr.values.push_back(format_bucket_text(r.bucket));
    cr.description = cr.name + ": weight " + NumberFormat::fixed(r.reach, 2);
    if (has_ev && std::isfinite(r.ev)) cr.description += ", EV " + o.format.ev(r.ev, pot);
    if (show_bucket) cr.description += ", " + format_bucket_text(r.bucket);
    return cr;
  };

  t.rows.reserve(page.rows.size());
  for (size_t i = 0; i < page.rows.size(); ++i) t.rows.push_back(fill_row(page.rows[i], int(i), ""));
  t.class_row = fill_row(page.totals, -1, "group");

  const std::string who = seat_display_name(node, seat);
  hp.caption = NumberFormat::thousands(int64_t(page.total_rows)) + " " + hand_noun(true, page.total_rows != 1) +
               "   " + who + (actor_shown ? " to act" : "");
  if (show_bucket) hp.caption += "   ·   " + hp.bucket_note;
  t.caption = hp.caption;
  return hp;
}

ComboTiles build_plo_hover_tiles(const NodeView& node, const HandTablePage& page, const std::string& group_label,
                                 const GridOptions& o, int seat, int max_tiles) {
  ComboTiles out;
  out.title = group_label;
  if (node.seats.empty() || page.rows.empty()) {
    out.empty_text = "Hover a group or hand";
    return out;
  }
  if (seat < 0 || size_t(seat) >= node.seats.size()) seat = node.header.actor >= 0 ? node.header.actor : 0;
  const bool actor_shown =
      node.header.actor == seat && !node.header.actions.empty() && (page.available & uint32_t(HandTableField::kFreq));
  const auto groups = group_actions(node.header.actions, o.palette, o.band_order, o.size_grouping, o.format,
                                    o.bucket_edges);
  const double pot = double(node.header.pot);
  const bool value_mode = shows_heat_map(o.mode);
  const auto [ca, cb] =
      o.mode == ViewMode::kCompareEv ? resolve_compare_actions(node, o) : std::pair<int, int>{-1, -1};
  const int count = std::min<int>(int(page.rows.size()), std::max(1, max_tiles));

  HeatScale scale;
  if (value_mode) {
    if (o.scale_override) {
      scale = *o.scale_override;
    } else {
      std::vector<double> vals;
      for (int i = 0; i < count; ++i)
        if (auto v = row_value_for_mode(page.rows[size_t(i)], o.mode, page.available, ca, cb, page.totals.reach))
          vals.push_back(*v);
      scale = value_heat_scale(o.mode, vals, page.totals.ev, pot, o.palette.heat);
    }
  }

  out.tiles.reserve(size_t(count));
  for (int i = 0; i < count; ++i) {
    const HandTableRow& r = page.rows[size_t(i)];
    ComboTile tile;
    tile.combo = i;
    tile.cards = parse_hand_cards(r.label);
    tile.state = 0;
    if (value_mode) {
      tile.heat = true;
      const auto v = row_value_for_mode(r, o.mode, page.available, ca, cb, page.totals.reach);
      const Rgb grey = *Rgb::from_hex("#3A3A3A");
      tile.fill = v ? scale.color(*v) : grey;
      if (v && o.mode == ViewMode::kEv && node.values_estimated) tile.fill = tile.fill.mix(grey, 0.35);
      if (v) {
        TileLine l;
        l.label = mode_label_str(o.mode);
        l.short_label = l.label;
        l.value = o.mode == ViewMode::kEv          ? ((node.values_estimated ? "~" : "") + o.format.ev(*v, pot))
                  : o.mode == ViewMode::kCompareEv ? signed_ev_text(o.format, *v, pot)
                                                   : NumberFormat::percent(*v, 1);
        tile.lines.push_back(std::move(l));
      }
    } else if (actor_shown && !r.freq.empty()) {
      double x = 0.0;
      for (const auto& grp : groups) {
        double w = 0.0;
        for (const int ai : grp.actions)
          if (size_t(ai) < r.freq.size()) w += std::max(0.0, r.freq[size_t(ai)]);
        if (w >= o.min_band) {
          tile.bands.push_back({0, grp.id, float(x), float(std::min(1.0, x + w)), grp.color, 0.0f, 1.0f});
        }
        x += w;
        TileLine l;
        l.label = grp.label;
        l.short_label = grp.short_label;
        l.swatch = true;
        l.color = grp.color;
        l.value = NumberFormat::percent(w, 0);
        l.value_template = "100%";
        tile.lines.push_back(std::move(l));
      }
      if (!tile.bands.empty()) tile.bands.back().x1 = 1.0f;
    }
    if ((page.available & uint32_t(HandTableField::kEv)) && std::isfinite(r.ev) && o.mode != ViewMode::kEv) {
      TileLine l;
      l.label = "EV";
      l.short_label = "EV";
      l.value = (node.values_estimated ? "~" : "") + o.format.ev(r.ev, pot);
      tile.lines.push_back(std::move(l));
    }
    tile.description = r.label;
    for (const auto& l : tile.lines) tile.description += ", " + l.label + " " + l.value;
    if ((page.available & uint32_t(HandTableField::kBucket)) && r.bucket >= 0)
      tile.description += ", " + format_bucket_text(r.bucket);
    out.tiles.push_back(std::move(tile));
  }

  out.grid = tile_grid(int(out.tiles.size()));
  const uint64_t extra = page.total_rows > uint64_t(out.tiles.size()) ? page.total_rows - uint64_t(out.tiles.size()) : 0;
  std::string header = group_label.empty() ? "Hands" : group_label;
  header += "   " + NumberFormat::thousands(int64_t(page.total_rows)) + " " + hand_noun(true, page.total_rows != 1);
  // plo_ui.md §4.6: single-hand / leaf Key chips and opponent blocker readout in the header line.
  if (!page.rows.empty() && page.total_rows <= kPloLeafTilesLimit) {
    const HandTableRow& lead = page.rows.front();
    std::string keys = format_key_chips(lead, false);
    if (lead.nut_rank > 0) {
      if (!keys.empty()) keys += " · ";
      keys += "Nut rank " + std::to_string(lead.nut_rank);
    }
    if (lead.straight_outs > 0) {
      if (!keys.empty()) keys += " · ";
      keys += std::to_string(lead.straight_outs) + " straight outs";
    }
    if (!keys.empty()) header += " · " + keys;
    if (lead.blocks >= 0.0 && std::isfinite(lead.blocks)) {
      const int opp = node.seats.size() == 2 ? (1 - seat) : -1;
      const std::string opp_name = opp >= 0 ? seat_display_name(node, opp) : "opponent";
      header += " · Removes " + NumberFormat::percent(lead.blocks, 1) + " of " + opp_name + "'s range";
    }
  }
  if (extra > 0) header += " (+" + NumberFormat::thousands(int64_t(extra)) + " · Hands tab)";
  out.title = std::move(header);
  return out;
}

// ---- PloBrowserState ---------------------------------------------------------------------------------------

void PloBrowserState::clear() {
  has_node_ = false;
  solution_id_.clear();
  node_ = {};
  caps_ = {};
  has_caps_ = false;
  table_available_ = 0;
  stamp_ = 0;
  solving_ = false;
  presets_.clear();
  active_preset_ = 0;
  chain_.clear();
  root_within_.clear();
  breadcrumb_ = {{"", "All"}};
  hovered_key_.clear();
  hovered_label_.clear();
  pinned_key_.clear();
  pinned_label_.clear();
  grid_inflight_id_ = 0;
  hands_inflight_id_ = 0;
  hands_inflight_within_.clear();
  hands_inflight_label_.clear();
  hands_offset_ = 0;
  hands_loaded_within_.clear();
  top2s_dirty_ = made_draw_dirty_ = key_cards_dirty_ = hands_dirty_ = false;
  top2s_page_.reset();
  made_draw_page_.reset();
  hands_page_raw_.reset();
  top2s_grid_ = {};
  made_draw_grid_ = {};
  key_cards_.clear();
  hands_page_ = {};
  hover_tiles_ = {};
  table_.set_context({});
}

void PloBrowserState::sync_node(const std::string& solution_id, const NodeView& node,
                                const gs::api::Capabilities* caps, const GridOptions& options,
                                const std::string& filter_text, bool solving,
                                const gs::api::CustomHandGroupVec& custom_groups) {
  const bool node_changed = !has_node_ || solution_id != solution_id_ || node.header.path != node_.header.path;
  const bool path_changed = has_node_ && node.header.path != node_.header.path;
  const bool street_changed = !has_node_ || postflop_node(node) != postflop_node(node_) ||
                              node.header.street != node_.header.street;
  const int resolved_seat = options.seat >= 0 && size_t(options.seat) < node.seats.size()
                                ? options.seat
                                : (node.header.actor >= 0 ? node.header.actor : 0);
  const bool seat_changed = !has_node_ || resolved_seat != seat_;
  const bool filter_changed = filter_text != filter_text_;
  const bool custom_changed = custom_groups.size() != custom_groups_.size() || [&] {
    for (size_t i = 0; i < custom_groups.size(); ++i)
      if (custom_groups[i].name != custom_groups_[i].name || custom_groups[i].expr != custom_groups_[i].expr)
        return true;
    return false;
  }();
  const bool bucket_next = show_bucket_column(caps, node);
  const bool bucket_changed = !has_node_ || bucket_next != show_bucket_;
  const uint32_t next_fields = plo_table_fields(options.mode, bucket_next);
  const bool fields_changed = !has_node_ || (next_fields & ~table_.settings().fields) != 0;

  has_node_ = true;
  solution_id_ = solution_id;
  node_ = node;
  has_caps_ = caps != nullptr;
  if (caps) caps_ = *caps;
  options_ = options;
  seat_ = resolved_seat;
  filter_text_ = filter_text;
  custom_groups_ = custom_groups;
  show_bucket_ = bucket_next;
  values_estimated_ = node.values_estimated;

  if (street_changed || bucket_changed || custom_changed || presets_.empty()) {
    presets_ = plo_chain_presets(node, has_caps_ ? &caps_ : nullptr, !custom_groups_.empty());
    if (chain_.empty() || street_changed) {
      active_preset_ = 0;
      chain_ = presets_.empty() ? std::vector<std::string>{"hand"} : presets_[0].chain;
    }
  }
  if (!plo_layout_available(layout_, node)) layout_ = PloHandLayout::kClasses;

  // The action filter names engine actions of one node, and the Browser drops it on navigation: so does this
  // state, or the Key cards corner and the action_reach sort would keep reading the old node's action indices.
  if (path_changed && !action_filter_.empty()) {
    action_filter_.clear();
    if (!saved_sort_key_.empty()) {
      sort_key_ = saved_sort_key_;
      sort_desc_ = saved_sort_desc_;
      saved_sort_key_.clear();
    }
  }

  if (node_changed || seat_changed) {
    root_within_.clear();
    breadcrumb_ = {{"", "All"}};
    hovered_key_.clear();
    hovered_label_.clear();
    pinned_key_.clear();
    pinned_label_.clear();
    hands_offset_ = 0;
    hands_loaded_within_.clear();
    grid_inflight_id_ = 0;
    hands_inflight_id_ = 0;
    top2s_page_.reset();
    made_draw_page_.reset();
    key_cards_.clear();
    hands_page_raw_.reset();
  }
  // Reset action-indexed sort keys when navigating to a node with fewer actions or a non-acting seat.
  if (!valid_action_sort_key(sort_key_, node_, seat_)) {
    sort_key_ = "default";
    sort_desc_ = true;
  }
  if (!valid_action_sort_key(hands_sort_key_, node_, seat_)) {
    hands_sort_key_ = "ev";
    hands_sort_desc_ = true;
  }

  // Context & settings for HandTableModel.
  HandTableContext ctx;
  ctx.solution = solution_id_;
  ctx.path = node_.header.path;
  ctx.seat = seat_;
  table_.set_context(ctx);
  apply_table_settings();

  // Values stamp: freeze sort order while solving and unfreeze when solving ends even at the same stamp.
  const uint64_t next_stamp = (uint64_t(node_.iteration) << 32) | uint64_t(node_.values_iteration);
  if (next_stamp != stamp_ || solving != solving_) {
    const bool stamp_changed = next_stamp != stamp_;
    stamp_ = next_stamp;
    solving_ = solving;
    table_.set_values_stamp(stamp_, solving);
    if (stamp_changed) {
      top2s_dirty_ = true;
      made_draw_dirty_ = postflop_node(node_);
      key_cards_dirty_ = postflop_node(node_);
      hands_dirty_ = true;
    }
  }

  if (node_changed || seat_changed || filter_changed || custom_changed || fields_changed || bucket_changed) {
    grid_inflight_id_ = 0;
    hands_inflight_id_ = 0;
    top2s_dirty_ = true;
    made_draw_dirty_ = postflop_node(node_);
    key_cards_dirty_ = postflop_node(node_);
    hands_dirty_ = true;
  } else {
    rederive_views(options_);
  }
}

void PloBrowserState::apply_table_settings() {
  HandTableSettings st;
  st.chain = chain_.empty() ? std::vector<std::string>{"hand"} : chain_;
  st.sort_key = sort_key_;
  st.descending = sort_desc_;
  st.filter = filter_text_;
  st.fields = plo_table_fields(options_.mode, show_bucket_);
  st.root_within = root_within_;
  st.custom_groups = custom_groups_;
  table_.set_settings(st);
}

bool PloBrowserState::set_layout(PloHandLayout l) {
  if (has_node_ && !plo_layout_available(l, node_)) return false;
  if (layout_ == l) return true;
  layout_ = l;
  if (l == PloHandLayout::kTopTwo && !top2s_page_) top2s_dirty_ = true;
  if (l == PloHandLayout::kMadeDraw && !made_draw_page_ && has_node_ && postflop_node(node_)) made_draw_dirty_ = true;
  if (l == PloHandLayout::kKeyCards && !key_cards_.has_page() && has_node_ && postflop_node(node_))
    key_cards_dirty_ = true;
  return true;
}

bool PloBrowserState::set_chain_preset(int index) {
  if (index < 0 || size_t(index) >= presets_.size()) return false;
  active_preset_ = index;
  chain_ = presets_[size_t(index)].chain;
  apply_table_settings();
  return true;
}

void PloBrowserState::set_chain(std::vector<std::string> chain) {
  if (chain.empty()) return;
  chain_ = std::move(chain);
  active_preset_ = -1;
  for (size_t i = 0; i < presets_.size(); ++i)
    if (presets_[i].chain == chain_) active_preset_ = int(i);
  apply_table_settings();
}

void PloBrowserState::drill_into(std::string within_key, PloHandLayout from_layout) {
  if (within_key.empty()) return;
  root_within_ = within_key;
  breadcrumb_ = build_breadcrumb(root_within_);
  chain_ = drill_chain_for(from_layout, has_node_ && postflop_node(node_), node_.header.street);
  active_preset_ = -1;
  for (size_t i = 0; i < presets_.size(); ++i)
    if (presets_[i].chain == chain_) active_preset_ = int(i);
  layout_ = PloHandLayout::kClasses;
  apply_table_settings();
  set_pinned(within_key, breadcrumb_.back().label, false);
}

bool PloBrowserState::pop_to_crumb(int index) {
  if (index < 0 || size_t(index) >= breadcrumb_.size()) return false;
  const std::string target = breadcrumb_[size_t(index)].within;
  if (target == root_within_) return false;
  root_within_ = target;
  breadcrumb_ = build_breadcrumb(root_within_);
  if (root_within_.empty() && !presets_.empty()) {
    active_preset_ = 0;
    chain_ = presets_[0].chain;
  }
  clear_pin();
  apply_table_settings();
  return true;
}

bool PloBrowserState::breadcrumb_up() {
  if (breadcrumb_.size() <= 1) return false;
  return pop_to_crumb(int(breadcrumb_.size()) - 2);
}

void PloBrowserState::sort_by(const std::string& key) {
  if (key.empty()) return;
  if (sort_key_ == key) {
    sort_desc_ = !sort_desc_;
  } else {
    sort_key_ = key;
    sort_desc_ = (key != "label");
  }
  saved_sort_key_.clear();
  apply_table_settings();
}

void PloBrowserState::set_action_filter(const ActionFilter& af) {
  if (af == action_filter_) return;
  const bool was_empty = action_filter_.empty();
  action_filter_ = af;
  if (!has_node_) return;
  key_cards_.rederive(node_, options_, seat_, action_filter_);  // PL7e: the corner follows the filter's action
  if (af.empty()) {
    if (!saved_sort_key_.empty()) {
      sort_key_ = saved_sort_key_;
      sort_desc_ = saved_sort_desc_;
      saved_sort_key_.clear();
      apply_table_settings();
    }
    return;
  }
  // plo_ui.md §4.3: with an action filter on, re-sort siblings by reach * action_freq.
  const int ai = af.front();
  if (seat_ == node_.header.actor && ai >= 0 && size_t(ai) < node_.header.actions.size()) {
    if (was_empty && saved_sort_key_.empty()) {
      saved_sort_key_ = sort_key_;
      saved_sort_desc_ = sort_desc_;
    }
    sort_key_ = "action_reach:" + std::to_string(ai);
    sort_desc_ = true;
    apply_table_settings();
  }
}

bool PloBrowserState::toggle_expand(int row) {
  const auto r = table_.row(row);
  if (!r.expandable) return false;
  return r.expanded ? table_.collapse(row) : table_.expand(row);
}

void PloBrowserState::set_hovered(const std::string& key, const std::string& label, bool leaf) {
  if (key == hovered_key_ && label == hovered_label_) return;
  hovered_key_ = key;
  hovered_label_ = label;
  hovered_leaf_ = leaf;
  if (pinned_key_.empty()) {
    hands_offset_ = 0;
    hands_inflight_id_ = 0;
    hands_dirty_ = true;
  }
}

void PloBrowserState::set_pinned(const std::string& key, const std::string& label, bool leaf) {
  if (key == pinned_key_ && label == pinned_label_) return;
  pinned_key_ = key;
  pinned_label_ = label;
  pinned_leaf_ = leaf;
  hands_offset_ = 0;
  hands_inflight_id_ = 0;
  hands_dirty_ = true;
}

void PloBrowserState::clear_pin() {
  if (pinned_key_.empty()) return;
  pinned_key_.clear();
  pinned_label_.clear();
  pinned_leaf_ = false;
  hands_offset_ = 0;
  hands_inflight_id_ = 0;
  hands_dirty_ = true;
}

const std::string& PloBrowserState::detail_within() const {
  return !pinned_key_.empty() ? pinned_key_ : !hovered_key_.empty() ? hovered_key_ : root_within_;
}

const std::string& PloBrowserState::detail_label() const {
  if (!pinned_key_.empty()) return pinned_label_;
  if (!hovered_key_.empty()) return hovered_label_;
  static const std::string kAll = "All hands";
  return breadcrumb_.size() > 1 ? breadcrumb_.back().label : kAll;
}

bool PloBrowserState::detail_is_leaf() const {
  return !pinned_key_.empty() ? pinned_leaf_ : !hovered_key_.empty() ? hovered_leaf_ : false;
}

void PloBrowserState::set_hands_offset(uint32_t offset) {
  if (offset == hands_offset_) return;
  hands_offset_ = offset;
  hands_inflight_id_ = 0;
  hands_dirty_ = true;
}

void PloBrowserState::set_hands_sort(const std::string& sort_key, bool descending) {
  if (sort_key == hands_sort_key_ && descending == hands_sort_desc_) return;
  hands_sort_key_ = sort_key;
  hands_sort_desc_ = descending;
  hands_offset_ = 0;
  hands_inflight_id_ = 0;
  hands_dirty_ = true;
}

std::vector<HandTableRequest> PloBrowserState::take_table_requests() {
  if (!has_node_) return {};
  return table_.requests();
}

std::optional<PloBrowserState::PendingGridQuery> PloBrowserState::take_grid_request() {
  if (!has_node_) return std::nullopt;
  const uint32_t fields = plo_table_fields(options_.mode, show_bucket_);
  if (layout_ == PloHandLayout::kTopTwo && top2s_dirty_) {
    top2s_dirty_ = false;
    PendingGridQuery pq;
    pq.id = next_aux_id_++;
    pq.layout = PloHandLayout::kTopTwo;
    pq.query = top2s_query(node_.header.path, seat_, filter_text_, fields);
    grid_inflight_id_ = pq.id;
    grid_inflight_layout_ = pq.layout;
    return pq;
  }
  if (layout_ == PloHandLayout::kMadeDraw && made_draw_dirty_ && postflop_node(node_)) {
    made_draw_dirty_ = false;
    PendingGridQuery pq;
    pq.id = next_aux_id_++;
    pq.layout = PloHandLayout::kMadeDraw;
    pq.query = made_draw_query(node_.header.path, seat_, filter_text_, fields);
    grid_inflight_id_ = pq.id;
    grid_inflight_layout_ = pq.layout;
    return pq;
  }
  if (layout_ == PloHandLayout::kKeyCards && key_cards_dirty_ && postflop_node(node_)) {
    key_cards_dirty_ = false;
    PendingGridQuery pq;
    pq.id = next_aux_id_++;
    pq.layout = PloHandLayout::kKeyCards;
    pq.query = key_cards_query(node_.header.path, seat_, filter_text_, fields);
    grid_inflight_id_ = pq.id;
    grid_inflight_layout_ = pq.layout;
    return pq;
  }
  return std::nullopt;
}

std::optional<PloBrowserState::PendingHandsQuery> PloBrowserState::take_hands_request() {
  if (!has_node_ || !hands_dirty_) return std::nullopt;
  hands_dirty_ = false;
  uint32_t fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
  if (options_.mode == ViewMode::kStrategyEv || options_.mode == ViewMode::kCompareEv)
    fields |= uint32_t(HandTableField::kActionEv);
  if (options_.mode == ViewMode::kEquity || options_.mode == ViewMode::kEqr)
    fields |= uint32_t(HandTableField::kEquity) | uint32_t(HandTableField::kEqr);
  if (postflop_node(node_))
    fields |= uint32_t(HandTableField::kFeatures) | uint32_t(HandTableField::kNutRank) |
              uint32_t(HandTableField::kStraightOuts) | uint32_t(HandTableField::kBlocks);
  if (show_bucket_) fields |= uint32_t(HandTableField::kBucket);

  PendingHandsQuery pq;
  pq.id = next_aux_id_++;
  pq.within = detail_within();
  pq.label = detail_label();
  pq.query = plo_hands_query(node_.header.path, seat_, pq.within, filter_text_, hands_sort_key_, hands_sort_desc_,
                             hands_offset_, kPloHandsPageSize, fields);
  hands_inflight_id_ = pq.id;
  hands_inflight_within_ = pq.within;
  hands_inflight_label_ = pq.label;
  hands_inflight_offset_ = hands_offset_;
  hands_inflight_leaf_ = detail_is_leaf();
  return pq;
}

void PloBrowserState::deliver_table(uint64_t id, const HandTablePage& page) {
  if (page.status.ok()) table_available_ = page.available;
  table_.deliver(id, page);
  // If HandTableModel collapsed a stale root_within to its parent on kNotFound, sync breadcrumb & pin.
  if (table_.settings().root_within != root_within_) {
    const std::string dropped = root_within_;
    root_within_ = table_.settings().root_within;
    breadcrumb_ = build_breadcrumb(root_within_);
    if (root_within_.empty() && !presets_.empty()) {
      active_preset_ = 0;
      chain_ = presets_[0].chain;
    }
    if (!pinned_key_.empty() &&
        (pinned_key_ == dropped ||
         (pinned_key_.size() > dropped.size() && pinned_key_.compare(0, dropped.size(), dropped) == 0 &&
          pinned_key_[dropped.size()] == '/'))) {
      clear_pin();
    }
  }
  rebuild_heat_scale();
}

void PloBrowserState::deliver_grid(uint64_t id, const HandTablePage& page) {
  if (id != grid_inflight_id_ || !has_node_) return;
  grid_inflight_id_ = 0;
  if (!page.status.ok()) return;
  if (grid_inflight_layout_ == PloHandLayout::kTopTwo) {
    top2s_page_ = page;
    top2s_grid_ = build_top2s_grid(node_, page, options_, seat_);
  } else if (grid_inflight_layout_ == PloHandLayout::kMadeDraw) {
    made_draw_page_ = page;
    made_draw_grid_ = build_made_draw_grid(node_, page, options_, seat_);
  } else if (grid_inflight_layout_ == PloHandLayout::kKeyCards) {
    key_cards_.set_page(node_, page, options_, seat_, action_filter_);
  }
}

void PloBrowserState::deliver_hands(uint64_t id, const HandTablePage& page) {
  if (id != hands_inflight_id_ || !has_node_) return;
  hands_inflight_id_ = 0;
  if (!page.status.ok()) {
    if (page.status.code == gs::api::Code::kNotFound) {
      hands_page_raw_.reset();
      hands_page_ = {};
      hover_tiles_ = {};
      hands_loaded_within_.clear();
      if (!pinned_key_.empty() && hands_inflight_within_ == pinned_key_) {
        pinned_key_.clear();
        pinned_label_.clear();
        pinned_leaf_ = false;
        hands_offset_ = 0;
        hands_dirty_ = true;
      }
      return;
    }
    if ((hands_sort_key_ == "ev" || hands_sort_key_ == "equity" || hands_sort_key_ == "eqr" ||
         hands_sort_key_.starts_with("action_ev:")) &&
        page.status.code == gs::api::Code::kInvalidArgument) {
      hands_sort_key_ = "reach";
      hands_sort_desc_ = true;
      hands_dirty_ = true;
    }
    return;
  }
  // If sorting by EV/Equity/EQR/ActionEV on a node without those fields, query_hands returns ok with
  // available bit 0 (sorted by hand id); fall back to reach descending so rows order meaningfully.
  const bool need_ev_sort = hands_sort_key_ == "ev" && !(page.available & uint32_t(HandTableField::kEv));
  const bool need_eq_sort = hands_sort_key_ == "equity" && !(page.available & uint32_t(HandTableField::kEquity));
  const bool need_eqr_sort = hands_sort_key_ == "eqr" && !(page.available & uint32_t(HandTableField::kEqr));
  const bool need_aev_sort =
      hands_sort_key_.starts_with("action_ev:") && !(page.available & uint32_t(HandTableField::kActionEv));
  if (need_ev_sort || need_eq_sort || need_eqr_sort || need_aev_sort) {
    hands_sort_key_ = "reach";
    hands_sort_desc_ = true;
    hands_dirty_ = true;
    return;
  }
  hands_page_raw_ = page;
  hands_loaded_within_ = hands_inflight_within_;
  hands_page_ = build_plo_hands_table(node_, page, hands_inflight_label_, options_, seat_, hands_inflight_offset_,
                                      kPloHandsPageSize, show_bucket_);
  const int tile_cap = hands_inflight_leaf_ ? int(kPloLeafTilesLimit) : int(kPloGroupTilesLimit);
  hover_tiles_ = build_plo_hover_tiles(node_, page, hands_inflight_label_, options_, seat_, tile_cap);
}

void PloBrowserState::rederive_views(const GridOptions& options) {
  options_ = options;
  if (!has_node_) return;
  if (top2s_page_) top2s_grid_ = build_top2s_grid(node_, *top2s_page_, options_, seat_);
  if (made_draw_page_) made_draw_grid_ = build_made_draw_grid(node_, *made_draw_page_, options_, seat_);
  key_cards_.rederive(node_, options_, seat_, action_filter_);
  if (hands_page_raw_) {
    hands_page_ = build_plo_hands_table(node_, *hands_page_raw_, detail_label(), options_, seat_, hands_offset_,
                                        kPloHandsPageSize, show_bucket_);
    const int tile_cap = detail_is_leaf() ? int(kPloLeafTilesLimit) : int(kPloGroupTilesLimit);
    hover_tiles_ = build_plo_hover_tiles(node_, *hands_page_raw_, detail_label(), options_, seat_, tile_cap);
  }
  rebuild_heat_scale();
}

int PloBrowserState::run_sync(const gs::api::Solution& sol) {
  int queries = 0;
  for (int round = 0; round < 64; ++round) {
    bool did = false;
    for (const auto& req : take_table_requests()) {
      deliver_table(req.id, sol.query_hands(req.query));
      ++queries;
      did = true;
    }
    if (auto gq = take_grid_request()) {
      deliver_grid(gq->id, sol.query_hands(gq->query));
      ++queries;
      did = true;
    }
    if (auto hq = take_hands_request()) {
      deliver_hands(hq->id, sol.query_hands(hq->query));
      ++queries;
      did = true;
    }
    if (!did) break;
  }
  return queries;
}

void PloBrowserState::rebuild_heat_scale() {
  if (!has_node_ || !shows_heat_map(options_.mode)) return;
  const double pot = double(node_.header.pot);
  const auto [ca, cb] =
      options_.mode == ViewMode::kCompareEv ? resolve_compare_actions(node_, options_) : std::pair<int, int>{-1, -1};
  const double total_reach = table_.totals() ? table_.totals()->reach : 0.0;
  std::vector<double> vals;
  const int n = std::min(table_.row_count(), 500);
  for (int i = 0; i < n; ++i) {
    const auto vr = table_.row(i);
    if (!vr.loaded || !vr.row) continue;
    if (auto v = row_value_for_mode(*vr.row, options_.mode, table_available_, ca, cb, total_reach))
      vals.push_back(*v);
  }
  const double range_ev = table_.totals() && (table_available_ & uint32_t(HandTableField::kEv)) ? table_.totals()->ev : 0.0;
  table_heat_scale_ = value_heat_scale(options_.mode, vals, range_ev, pot, options_.palette.heat);
}

std::string PloBrowserState::totals_text() const {
  return format_plo_totals(table_.totals(), !filter_text_.empty());
}

// ---- PL7c: Copy Range & CSV/TSV export for PLO nodes -------------------------------------------------------

HandTableQuery plo_copy_range_query(const std::string& path, int seat, const std::string& filter, uint32_t offset,
                                    uint32_t limit, uint64_t epoch) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {"iso"};
  q.filter = filter;
  q.sort_key = "reach";
  q.descending = true;
  q.offset = offset;
  q.limit = std::clamp<uint32_t>(limit, 1, 5000);
  q.fields = uint32_t(HandTableField::kFreq);
  q.epoch = epoch;
  return q;
}

std::string plo_copy_range_text(const gs::api::HandTableRowVec& iso_rows, const std::vector<int>& actions,
                                bool* rounded) {
  if (rounded) *rounded = false;
  std::string out;
  bool any_rounded = false;
  for (const auto& r : iso_rows) {
    if (r.label.empty() || !(r.reach > 0)) continue;
    // Mean weight per hand of the class in [0, 1].
    const double base_w = r.hands > 0 ? std::clamp(r.reach / double(r.hands), 0.0, 1.0)
                                      : (r.combos > 0 ? std::clamp(r.reach / r.combos, 0.0, 1.0) : 1.0);
    double w = base_w;
    if (!actions.empty()) {
      double af = 0.0;
      for (const int ai : actions)
        if (ai >= 0 && size_t(ai) < r.freq.size()) af += std::max(0.0, r.freq[size_t(ai)]);
      w *= std::clamp(af, 0.0, 1.0);
    }
    const double pct_exact = w * 100.0;
    const int pct = int(std::llround(pct_exact));
    if (pct_exact > 1e-6 && std::abs(pct_exact - double(pct)) > 1e-4) any_rounded = true;
    if (pct <= 0) continue;
    if (!out.empty()) out += ", ";
    out += r.label;
    if (pct < 100) out += "@" + std::to_string(pct);
  }
  if (rounded) *rounded = any_rounded;
  return out;
}

std::string plo_node_copy_range(const gs::api::Solution& sol, const NodeView& node, int seat,
                                const std::string& filter_text, const std::vector<int>& actions, bool* rounded) {
  if (seat < 0 || size_t(seat) >= node.seats.size()) return "";
  gs::api::HandTableRowVec all_rows;
  uint32_t offset = 0;
  constexpr uint32_t kPage = 5000;
  for (int guard = 0; guard < 10; ++guard) {
    const HandTablePage p = sol.query_hands(plo_copy_range_query(node.header.path, seat, filter_text, offset, kPage));
    if (!p.status.ok() || p.rows.empty()) break;
    all_rows.insert(all_rows.end(), p.rows.begin(), p.rows.end());
    offset += uint32_t(p.rows.size());
    if (offset >= p.total_rows) break;
  }
  return plo_copy_range_text(all_rows, actions, rounded);
}

std::string plo_table_tsv(const PloBrowserState& state, const GridOptions& options) {
  if (!state.has_node()) return "";
  const auto& node = state.node();
  const auto cols = plo_action_columns(node, options);
  std::string out = "Group\t%Range\tHands";
  for (const auto& c : cols) out += "\t" + c.label;
  out += "\tEV\tEquity";
  if (state.show_bucket()) out += "\tBucket";
  out += "\n";
  const double total_reach = state.table().totals() ? state.table().totals()->reach : 0.0;
  const int n = state.table().row_count();
  for (int i = 0; i < n; ++i) {
    const auto vr = state.table().row(i);
    if (!vr.loaded || !vr.row) continue;
    const auto d = format_plo_table_row(vr, node, options, {}, state.table_heat_scale(), total_reach,
                                        state.show_bucket(), state.values_estimated(), state.table_available_fields());
    out += std::string(size_t(d.depth) * 2, ' ') + d.label + "\t" + d.range_pct + "\t" + d.hands_text;
    for (size_t k = 0; k < cols.size(); ++k) out += "\t" + (k < d.action_freqs.size() ? d.action_freqs[k] : "");
    out += "\t" + d.ev_text + "\t" + d.eq_text;
    if (state.show_bucket()) out += "\t" + d.bucket_text;
    out += "\n";
  }
  return out;
}

std::string plo_node_csv(const PloBrowserState& state, const NumberFormat& format) {
  if (!state.has_node()) return "";
  const auto& node = state.node();
  const uint32_t avail = state.table_available_fields();
  const bool has_ev = (avail & uint32_t(HandTableField::kEv)) != 0;
  const bool has_eq = (avail & uint32_t(HandTableField::kEquity)) != 0;
  std::string out = "# path: " + node.header.path + "\n";
  out += "# iteration: " + std::to_string(node.iteration) + "\n";
  out += "group,depth,hands,reach,ev,equity";
  for (const auto& a : node.header.actions) out += "," + a.token;
  out += "\n";
  const double pot = double(node.header.pot);
  const int n = state.table().row_count();
  for (int i = 0; i < n; ++i) {
    const auto vr = state.table().row(i);
    if (!vr.loaded || !vr.row) continue;
    const auto& r = *vr.row;
    out += csv_escape(r.label) + "," + std::to_string(vr.depth) + "," + std::to_string(r.hands) + "," +
           NumberFormat::fixed(r.reach, 4) + "," +
           (has_ev && std::isfinite(r.ev) ? format.ev(r.ev, pot) : "") + "," +
           (has_eq && std::isfinite(r.equity) ? NumberFormat::fixed(r.equity * 100.0, 2) : "");
    for (size_t ai = 0; ai < node.header.actions.size(); ++ai) {
      out += ",";
      if (ai < r.freq.size()) out += NumberFormat::fixed(r.freq[ai] * 100.0, 2);
    }
    out += "\n";
  }
  return out;
}

// ---- PL7e: the shared group-grid cell code ------------------------------------------------------------------

void populate_group_grid_cell(GridCell& c, std::vector<GridBand>& bands_out, int cell_idx, const HandTableRow& r,
                              const std::vector<ActionGroup>& groups, const GridOptions& o, bool actor_shown,
                              bool value_mode, const HeatScale& scale, uint32_t avail, double total_reach,
                              double max_reach, double pot, int compare_a, int compare_b, bool values_estimated,
                              bool show_range_pct_corner) {
  populate_grid_cell(c, bands_out, cell_idx, r, groups, o, actor_shown, value_mode, scale, avail, total_reach,
                     max_reach, pot, compare_a, compare_b, values_estimated, show_range_pct_corner);
}

std::optional<double> group_row_value(const HandTableRow& r, ViewMode mode, uint32_t avail, int compare_a,
                                      int compare_b, double total_reach) {
  return row_value_for_mode(r, mode, avail, compare_a, compare_b, total_reach);
}

std::string group_grid_seat_name(const NodeView& node, int seat) { return seat_display_name(node, seat); }

}  // namespace gs::app
