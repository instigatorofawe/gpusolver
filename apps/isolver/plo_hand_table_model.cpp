#include "plo_hand_table_model.hpp"

#include <algorithm>

#include "component_adapters.hpp"

namespace isolver {

namespace {

using pk::color;
using pk::str;

void set_band_slot(PloTableRowData& d, int slot, const gs::app::GridBand& b) {
  const slint::Color col = color(b.color);
  switch (slot) {
    case 0:
      d.b0_x0 = b.x0;
      d.b0_x1 = b.x1;
      d.b0_color = col;
      break;
    case 1:
      d.b1_x0 = b.x0;
      d.b1_x1 = b.x1;
      d.b1_color = col;
      break;
    case 2:
      d.b2_x0 = b.x0;
      d.b2_x1 = b.x1;
      d.b2_color = col;
      break;
    case 3:
      d.b3_x0 = b.x0;
      d.b3_x1 = b.x1;
      d.b3_color = col;
      break;
    case 4:
      d.b4_x0 = b.x0;
      d.b4_x1 = b.x1;
      d.b4_color = col;
      break;
    case 5:
      d.b5_x0 = b.x0;
      d.b5_x1 = b.x1;
      d.b5_color = col;
      break;
    default:
      break;
  }
}

void set_af_slot(PloTableRowData& d, int slot, const std::string& val) {
  const slint::SharedString s = str(val);
  switch (slot) {
    case 0:
      d.af0 = s;
      break;
    case 1:
      d.af1 = s;
      break;
    case 2:
      d.af2 = s;
      break;
    case 3:
      d.af3 = s;
      break;
    case 4:
      d.af4 = s;
      break;
    case 5:
      d.af5 = s;
      break;
    default:
      break;
  }
}

}  // namespace

void PloHandTableSlintModel::set_display_state(const gs::app::GridOptions& options,
                                               const gs::app::ActionFilter& action_filter,
                                               const std::string& pinned_key) {
  options_ = options;
  action_filter_ = action_filter;
  pinned_key_ = pinned_key;
}

void PloHandTableSlintModel::apply_changes() {
  if (!state_) return;
  const auto changes = state_->table().take_changes();
  if (changes.empty()) return;
  int structural = 0;
  for (const auto& c : changes) {
    if (c.kind == gs::app::HandTableChange::Kind::kReset) {
      this->notify_reset();
      return;
    }
    if (c.kind == gs::app::HandTableChange::Kind::kInserted ||
        c.kind == gs::app::HandTableChange::Kind::kRemoved) {
      ++structural;
    }
  }
  // When multiple structural operations (e.g. kRemoved + kInserted) were coalesced against an already-updated
  // row_count(), replaying them individually can mismatch Slint's ListView row indices: issue a single reset.
  if (structural > 1) {
    this->notify_reset();
    return;
  }
  for (const auto& c : changes) {
    switch (c.kind) {
      case gs::app::HandTableChange::Kind::kReset:
        this->notify_reset();
        break;
      case gs::app::HandTableChange::Kind::kInserted:
        if (c.count > 0) this->notify_row_added(size_t(c.index), size_t(c.count));
        break;
      case gs::app::HandTableChange::Kind::kRemoved:
        if (c.count > 0) this->notify_row_removed(size_t(c.index), size_t(c.count));
        break;
      case gs::app::HandTableChange::Kind::kChanged:
        for (int k = 0; k < c.count; ++k) this->notify_row_changed(size_t(c.index + k));
        break;
    }
  }
}

void PloHandTableSlintModel::notify_all_changed() {
  if (!state_) return;
  const size_t n = row_count();
  if (n == 0) return;
  if (n <= 256) {
    for (size_t i = 0; i < n; ++i) this->notify_row_changed(i);
  } else {
    this->notify_reset();
  }
}

size_t PloHandTableSlintModel::row_count() const {
  return state_ ? size_t(std::max(0, state_->table().row_count())) : 0;
}

std::optional<PloTableRowData> PloHandTableSlintModel::row_data(size_t i) const {
  if (!state_ || i >= row_count()) return std::nullopt;
  const gs::app::HandTableVisibleRow vr = state_->table().row(int(i));
  const double total_reach = state_->table().totals() ? state_->table().totals()->reach : 0.0;
  const gs::app::PloTableRowDisplay disp = gs::app::format_plo_table_row(
      vr, state_->node(), options_, action_filter_, state_->table_heat_scale(), total_reach, state_->show_bucket(),
      state_->values_estimated(), state_->table_available_fields());

  PloTableRowData d{};
  d.key = str(disp.key);
  d.label = str(disp.label);
  d.depth = disp.depth;
  d.loaded = disp.loaded;
  d.expandable = disp.expandable;
  d.expanded = disp.expanded;
  d.selected = !pinned_key_.empty() && disp.key == pinned_key_;
  d.heat = disp.heat;
  d.heat_color = color(disp.heat_color);
  d.heat_ink = color(disp.heat_ink);
  d.heat_text = str(disp.heat_text);
  d.bar_width = disp.bar_width;
  const int nb = std::min<int>(6, int(disp.bands.size()));
  d.band_count = nb;
  for (int k = 0; k < nb; ++k) {
    gs::app::GridBand b = disp.bands[size_t(k)];
    if (k == 5 && disp.bands.size() > 6) b.x1 = disp.bands.back().x1;
    set_band_slot(d, k, b);
  }
  d.range_pct = str(disp.range_pct);
  d.hands_text = str(disp.hands_text);
  const int na = std::min<int>(6, int(disp.action_freqs.size()));
  for (int k = 0; k < na; ++k) set_af_slot(d, k, disp.action_freqs[size_t(k)]);
  d.ev_text = str(disp.ev_text);
  d.eq_text = str(disp.eq_text);
  d.bucket_text = str(disp.bucket_text);
  d.description = str(disp.description);
  return d;
}

}  // namespace isolver
