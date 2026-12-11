#include "session/omaha_backend.hpp"

#include <cstdio>
#include <stdexcept>

#include "gpusolver/build_info.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/thread_pool.hpp"
#include "session/json_lite.hpp"
#include "spot/spot_key.hpp"

namespace gs::session {

namespace {

ThreadQos qos_of(api::Performance perf) {  // HuBackend::qos_for (gui.md §3.6)
  switch (perf) {
    case api::Performance::kBackground:
      return ThreadQos::kUtility;
    case api::Performance::kMax:
      return ThreadQos::kUserInteractive;
    case api::Performance::kBalanced:
      break;
  }
  return ThreadQos::kUserInitiated;
}

std::string gb(uint64_t b) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / 1e9);
  return buf;
}

}  // namespace

OmahaBackend::OmahaBackend() = default;
OmahaBackend::~OmahaBackend() = default;

void OmahaBackend::build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) {
  nav_.reset();
  solver_.reset();
  tree_.reset();
  log_ = log;
  set_phase("tree");
  eopt_ = spot::parse_omaha_engine_json(req.options.engine_json);
  const spot::CheckResult r = spot::check(req.spot_json);
  if (const api::Diagnostic* e = r.first_error(); e && r.legacy)
    throw BuildError(api::Code::kFormat, e->pointer + ": " + e->message);
  if (const api::Diagnostic* e = r.first_error())
    throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
  spot_ = *r.hu;
  spot_json_ = r.normalized_json;
  spot_key_ = r.spot_key;
  if (spot_.variant == Variant::kNlhe)
    throw std::invalid_argument("/game/variant: " + spot::omaha_variant_message());
  for (const api::Diagnostic& d : r.diagnostics)
    if (d.severity == 1) log("Warning: " + d.pointer + ": " + d.message);
  tree_ = std::make_unique<ActionTree>(spot_.tree);

  // The memory check before anything large is allocated (pl4.md §11.5): hand counts, then the estimate with
  // the subset-bin bound.
  std::array<int, 2> n{};
  try {
    n = spot::omaha_hand_counts(spot_);
  } catch (const spot::SpotError& e) {
    throw std::invalid_argument(e.pointer + ": " + e.what());
  }
  const int threads = req.options.threads;  // 0 = all cores
  const spot::OmahaMemoryPlan plan = spot::omaha_memory(*tree_, spot_.variant, n, threads);
  const uint64_t avail = spot::omaha_available_bytes(eopt_);
  {
    char buf[240];
    std::snprintf(
        buf, sizeof buf, "Building tree... %s, %d flop / %d turn / %d river decisions; %d / %d hands; %s",
        std::string(variant_name(spot_.variant)).c_str(), tree_->count(Street::kFlop, NodeKind::kDecision),
        tree_->count(Street::kTurn, NodeKind::kDecision), tree_->count(Street::kRiver, NodeKind::kDecision),
        n[0], n[1], gb(plan.total()).c_str());
    log(buf);
  }
  if (plan.total() > avail) {
    const std::string m =
        "this spot needs " + gb(plan.total()) + " of memory, " + gb(avail) + " is available";
    if (eopt_.memory_check)
      throw BuildError(api::Code::kOutOfMemory,
                       m + " (narrow the ranges or the tree; engine option memory_check: "
                           "false builds anyway)");
    log("Warning: " + m + "; memory_check is off");
  }

  std::array<HandSet, 2> hands;
  try {
    hands = spot::omaha_hand_sets(spot_);
  } catch (const spot::SpotError& e) {
    throw std::invalid_argument(e.pointer + ": " + e.what());
  }
  set_phase("allocating");
  perf_ = req.options.perf;
  const ThreadQos qos = qos_of(perf_);
  if (!set_current_thread_qos(qos)) log("Warning: could not set the solver's thread priority");
  OmahaSolverOptions o;
  o.num_threads = threads;
  o.qos = qos;
  solver_ = std::make_unique<OmahaSolver>(*tree_, spot_.board, std::move(hands), spot_.variant, o);
  {
    char buf[200];
    std::snprintf(buf, sizeof buf, "Allocated %s (strategies %s), %d threads%s",
                  gb(solver_->memory_bytes()).c_str(), gb(solver_->strategy_bytes()).c_str(),
                  solver_->num_threads(), solver_->river_pass() ? ", river pass" : "");
    log(buf);
  }
  nav::SpotMeta meta;
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = meta.seats[size_t(s)];
    m.id = spot_.seat_id[size_t(s)];
    m.role = s == 0 ? "OOP" : "IP";
    m.stack = tree_->config().effective_stack;
    // Engine chips (as compile_hu_spot).
    m.start_committed = spot_.start_committed[size_t(s)] / spot_.chip_unit;
  }
  // Tree-only mode: no hold'em hands, no isomorphism; the solver's boards are every card in the same order.
  nav_ = std::make_unique<nav::Navigator>(*tree_, spot_.board, std::array<std::vector<Hole>, 2>{},
                                          std::array<std::vector<float>, 2>{}, false, std::move(meta));
  measured_it_ = UINT32_MAX;
  have_ev_ = false;
}

uint64_t OmahaBackend::memory_bytes() const { return solver_ ? uint64_t(solver_->memory_bytes()) : 0; }

api::Capabilities OmahaBackend::capabilities() const {
  api::Capabilities c;
  c.exact_values = true;
  c.exploitability = true;
  c.node_locking = false;
  c.tree_editing = false;
  c.resumable = false;
  c.isomorphism = false;
  c.save_modes = 0;
  c.variants = {std::string(variant_name(spot_.variant))};
  c.limits = {std::string(limit_name(spot_.tree.limit))};
  return c;
}

std::string OmahaBackend::provenance_json() const {
  std::string s =
      "{\"engine\":\"hu_postflop_omaha\",\"version\":" + json::quote(build_info()) +
      ",\"backend\":\"cpu\",\"options\":{\"memory_check\":" + (eopt_.memory_check ? "true" : "false") + "}";
  if (solver_) s += ",\"iterations\":" + std::to_string(solver_->iterations());
  return s + "}";
}

void OmahaBackend::set_performance(api::Performance perf, int32_t threads) {
  perf_ = perf;
  set_current_thread_qos(qos_of(perf));
  if (solver_)
    solver_->set_num_threads(eopt_.memory_check ? threads_that_fit(threads) : threads);  // 0 = all cores
}

int OmahaBackend::threads_that_fit(int32_t threads) const {
  // The build checked its own thread count (pl4.md §11.5); more threads add workspaces, terminal scratch and
  // (river roots) the river-pass rows, so a raise checks the extra bytes against the memory available now.
  const int cur = solver_->num_threads();
  const int want = threads > 0 ? threads : default_thread_count();
  if (want <= cur) return want;  // fewer threads never need more memory
  const uint64_t now = solver_->memory_bytes(), avail = spot::omaha_available_bytes(eopt_);
  for (int t = want; t > cur; --t) {
    const uint64_t need = solver_->memory_at_threads(t).total();
    if (need > now && need - now > avail) continue;
    if (t < want && log_)
      log_("Warning: " + std::to_string(t) + " threads instead of " + std::to_string(want) +
           ": more would need more than the available " + gb(avail));
    return t;
  }
  if (log_)
    log_("Warning: kept " + std::to_string(cur) + " threads: " + std::to_string(want) + " would need " +
         gb(solver_->memory_at_threads(want).total() - now) + " more, " + gb(avail) + " is available");
  return cur;
}

int32_t OmahaBackend::threads() const { return solver_ ? solver_->num_threads() : 0; }

void OmahaBackend::iterate(uint32_t n) { solver_->iterate(int(n)); }

uint32_t OmahaBackend::iteration() const { return solver_ ? solver_->iterations() : 0; }

api::MetricVec OmahaBackend::measure() {
  const uint32_t it = solver_->iterations();
  if (it != measured_it_) {
    // As HuBackend::measure: with rake the mean best-response gain subtracts the profile's own values.
    br_ = solver_->best_response_values();
    expl_chips_ = 0.5 * (br_[0] + br_[1]);
    if (tree_->config().raked()) {
      const auto cur = solver_->current_values();
      expl_chips_ = 0.5 * ((br_[0] - cur[0]) + (br_[1] - cur[1]));
    }
    measured_it_ = it;
  }
  const double pot = double(tree_->config().starting_pot);
  api::MetricVec m = {{"exploitability_pct", 100.0 * expl_chips_ / pot, it},
                      {"exploitability_chips", expl_chips_, it},
                      {"mes_seat0", br_[0] + 0.5 * pot, it},
                      {"mes_seat1", br_[1] + 0.5 * pot, it}};
  if (have_ev_) {
    m.push_back({"ev_seat0", ev_[0], ev_it_});
    m.push_back({"ev_seat1", ev_[1], ev_it_});
  }
  return m;
}

void OmahaBackend::value_pass() {
  const OmahaRootValues rv = solver_->root_values();
  ev_ = rv.game_value;
  ev_it_ = solver_->iterations();
  have_ev_ = true;
}

// ---------------------------------------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------------------------------------

OmahaBackend::PathState OmahaBackend::path_state(const nav::Walk& w) const {
  PathState ps;
  ps.boards.assign(w.size(), 0);
  ps.reach.resize(w.size());
  for (int p = 0; p < 2; ++p) ps.reach[0][size_t(p)] = solver_->hands(p).weights;
  for (size_t i = 0; i + 1 < w.size(); ++i) {
    const TreeNode& n = tree_->node(w.nodes[i]);
    ps.reach[i + 1] = ps.reach[i];
    ps.boards[i + 1] = ps.boards[i];
    if (w.steps[i].deal) {
      // The child instance dealing this card (boards ascend by card within a parent, as OmahaSolver builds
      // them).
      const Street next = tree_->node(w.nodes[i + 1]).street;
      const auto [b0, b1] = solver_->child_boards(n.street, ps.boards[i]);
      int found = -1;
      for (int cb = b0; cb < b1 && found < 0; ++cb) {
        const BoardInstance& bi = solver_->board(next, cb);
        if (bi.cards[size_t(bi.num_cards - 1)] == w.steps[i].solved) found = cb;
      }
      if (found < 0) throw std::logic_error("OmahaBackend: dealt card has no board instance");
      ps.boards[i + 1] = found;
      const CardMask c = card_bit(w.steps[i].solved);
      for (int p = 0; p < 2; ++p) {
        const auto& masks = solver_->hands(p).masks;
        auto& r = ps.reach[i + 1][size_t(p)];
        for (size_t h = 0; h < r.size(); ++h)
          if (masks[h] & c) r[h] = 0.f;
      }
    } else if (n.kind == NodeKind::kDecision) {
      const int p = n.player, nh = solver_->num_hands(p), a = w.steps[i].action;
      const std::vector<float> st = solver_->average_strategy({w.nodes[i], ps.boards[i]});
      auto& r = ps.reach[i + 1][size_t(p)];
      for (int h = 0; h < nh; ++h) r[size_t(h)] *= st[size_t(a) * size_t(nh) + size_t(h)];
    }
  }
  return ps;
}

void OmahaBackend::fill_range_fields(const nav::Walk& w, const PathState& ps, const api::NodeQuery& q,
                                     api::NodeView& v) const {
  const size_t last = w.size() - 1;
  const TreeNode& n = tree_->node(w.nodes[last]);
  for (int s = 0; s < 2; ++s) {
    double combos = 0;
    for (float x : ps.reach[last][size_t(s)]) combos += x;
    v.seat_combos.push_back(combos);
  }
  if (n.kind == NodeKind::kDecision && (q.fields & api::kStrategy)) {
    const int p = n.player, nh = solver_->num_hands(p), k = n.num_children;
    const std::vector<float> st = solver_->average_strategy({w.nodes[last], ps.boards[last]});
    const auto& r = ps.reach[last][size_t(p)];
    const double tot = v.seat_combos[size_t(p)];
    for (int a = 0; a < k; ++a) {
      double cmb = 0;
      for (int h = 0; h < nh; ++h)
        if (r[size_t(h)] > 0.f) cmb += double(r[size_t(h)]) * st[size_t(a) * size_t(nh) + size_t(h)];
      v.action_combos.push_back(cmb);
      v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
    }
    v.header.action_freq = v.action_freq;
  }
  // Root values (the value pass's game values); deeper nodes wait for PL6.
  if ((q.fields & api::kValues) && last == 0 && have_ev_ && ev_it_ > 0) {
    v.seat_ev = {ev_[0], ev_[1]};
    v.values_iteration = ev_it_;
    v.values_stale = ev_it_ != solver_->iterations();
  }
}

void OmahaBackend::fill_line_freqs(const nav::Walk& w, const PathState& ps,
                                   std::vector<api::NodeHeader>& line) const {
  for (size_t i = 0; i < line.size() && i < w.size(); ++i) {
    const TreeNode& n = tree_->node(w.nodes[i]);
    if (n.kind != NodeKind::kDecision) continue;
    const int p = n.player, nh = solver_->num_hands(p);
    const std::vector<float> st = solver_->average_strategy({w.nodes[i], ps.boards[i]});
    const auto& r = ps.reach[i][size_t(p)];
    double tot = 0;
    std::vector<double> f(size_t(n.num_children), 0.0);
    for (int h = 0; h < nh; ++h) {
      if (r[size_t(h)] <= 0.f) continue;
      tot += r[size_t(h)];
      for (int a = 0; a < n.num_children; ++a)
        f[size_t(a)] += double(r[size_t(h)]) * st[size_t(a) * size_t(nh) + size_t(h)];
    }
    for (double& x : f) x = tot > 0 ? x / tot : 0;
    line[i].action_freq = std::move(f);
  }
}

PathResolution OmahaBackend::resolve(const std::string& path) {
  const nav::Navigator::Resolution r = nav_->resolve(path);
  return {r.status, r.display_path, r.resolved_path, r.suit_perm};
}

std::string OmahaBackend::canonical_path(const std::string& any_form, api::Status& out) {
  return nav_->canonical_path(any_form, out);
}

api::LineResult OmahaBackend::line(const std::string& path) {
  api::LineResult r = nav_->line(path);
  if (!r.status.ok()) return r;
  api::Status st;
  if (const auto w = nav_->walk(path, st)) fill_line_freqs(*w, path_state(*w), r.nodes);
  return r;
}

// Root values on request (the hold'em engine's rule, nodeview.md §6): a query that does not allow stale
// values runs a value pass first when the last one is older than the solve.
void OmahaBackend::refresh_values(const api::NodeQuery& q) {
  if ((q.fields & api::kValues) && !q.allow_stale_values && (!have_ev_ || ev_it_ != solver_->iterations()))
    value_pass();
}

api::NodeView OmahaBackend::node(const api::NodeQuery& q) {
  refresh_values(q);
  api::NodeView v = nav_->node(q, solver_->iterations());
  if (!v.status.ok()) return v;
  api::Status st;
  if (const auto w = nav_->walk(q.path, st)) fill_range_fields(*w, path_state(*w), q, v);
  return v;
}

api::NavResult OmahaBackend::navigate(const api::NodeQuery& q) {
  refresh_values(q);
  api::NavResult r = nav_->navigate(q, solver_->iterations());
  if (!r.status.ok()) return r;
  api::Status st;
  if (const auto w = nav_->walk(q.path, st)) {
    const PathState ps = path_state(*w);
    fill_range_fields(*w, ps, q, r.node);
    fill_line_freqs(*w, ps, r.line);
  }
  return r;
}

api::ChanceView OmahaBackend::chance(const std::string& path) { return nav_->chance(path); }

api::SaveResult OmahaBackend::save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) {
  (void)file;
  (void)mode;
  (void)ctx;
  api::SaveResult r;
  r.status = {api::Code::kUnsupported, "saving PLO solutions is not available yet (package PL5)", ""};
  return r;
}

}  // namespace gs::session
