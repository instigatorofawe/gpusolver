#include "live_layout.hpp"

#include <memory>
#include <vector>

#include "app/live_fields.hpp"
#include "tree_tab.hpp"

namespace isolver {

LiveProbeRect live_probe(const LiveLayout& g, int slot) {
  const auto m = g.get_probes();
  if (!m || slot < 0 || size_t(slot) >= m->row_count()) return {};
  const auto r = m->row_data(size_t(slot));
  if (!r) return {};
  return {r->x, r->y, r->width, r->height, r->elided, r->wrapped};
}

void clear_live_probes(const LiveLayout& g) {
  const auto m = g.get_probes();
  if (!m) return;
  for (size_t i = 0; i < m->row_count(); ++i)
    if (const auto r = m->row_data(i); r && (r->width > 0 || r->height > 0)) m->set_row_data(i, LiveRect{});
  g.set_probe_epoch(g.get_probe_epoch() + 1);
}

void init_live_layout(const LiveLayout& g) {
  g.set_probes(std::make_shared<slint::VectorModel<LiveRect>>(std::vector<LiveRect>(size_t(live_slot::kCount))));
  g.set_probes_on(tree_probes_enabled());
  // Probes that reported before the model existed (init runs at the window's creation) report again.
  g.set_probe_epoch(g.get_probe_epoch() + 1);
  g.set_iteration_template(slint::SharedString(gs::app::live::kIterationTemplate));
  g.set_elapsed_template(slint::SharedString(gs::app::live::kElapsedTemplate));
  g.set_state_template(slint::SharedString(gs::app::live::state_template()));
  g.set_exploit_template(slint::SharedString(gs::app::live::kExploitTemplate));
}

void push_live_templates(const LiveLayout& g, std::string_view engine_id) {
  // Slint skips equal values: no relayout unless the engine (its metric's unit) changed.
  g.set_metric_template(slint::SharedString(gs::app::live::readout_metric_template(engine_id)));
}

}  // namespace isolver
