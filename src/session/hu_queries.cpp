// HuBackend queries (E5: the E1/E2 interim resolver is replaced by src/nav's Navigator, E3). Paths,
// Pio ids, links, isomorphic cards, line headers, chance views and the structural NodeView fields come from
// nav::Navigator over the live tree and solver; the C5 value fields from fill_values() (E2's
// ValueEvaluator), plugged in through nav::ValueSource::fill.
#include "gsol/node_fill.hpp"
#include "session/hu_backend.hpp"

namespace gs::session {

void HuBackend::attach_navigator() {
  nav_.reset();
  nav_values_.reset();
  if (!solver_) return;
  nav::SpotMeta meta;
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = meta.seats[size_t(s)];
    m.id = spot_.seat_ids[size_t(s)];
    m.role = spot_.roles[size_t(s)];
    m.stack = tree_->config().effective_stack;
    m.start_committed = spot_.start_committed[size_t(s)];
  }
  nav_values_ = std::make_unique<solfile::EvaluatorValueSource>(*solver_, *values_, [this] { value_pass(); });
  nav_ = std::make_unique<nav::Navigator>(*solver_, spot_.board, eopt_.isomorphism, std::move(meta));
  nav_->set_value_source(nav_values_.get());
}

PathResolution HuBackend::resolve(const std::string& path) {
  const nav::Navigator::Resolution r = nav_->resolve(path);
  return {r.status, r.display_path, r.resolved_path, r.suit_perm};
}

std::string HuBackend::canonical_path(const std::string& any_form, api::Status& out) {
  return nav_->canonical_path(any_form, out);
}

api::LineResult HuBackend::line(const std::string& path) { return nav_->line(path); }

api::NodeView HuBackend::node(const api::NodeQuery& q) { return nav_->node(q, solver_->iterations()); }

api::NavResult HuBackend::navigate(const api::NodeQuery& q) { return nav_->navigate(q, solver_->iterations()); }

api::ChanceView HuBackend::chance(const std::string& path) { return nav_->chance(path); }

void HuBackend::fill_values(NodeRef at, uint32_t fields, bool allow_stale, api::NodeView& v,
                            const std::array<uint8_t, 4>& suit_perm) {
  solfile::fill_node_values(*solver_, *values_, at, fields, allow_stale, v, suit_perm, [this] { value_pass(); });
}

}  // namespace gs::session
