#include "session/omaha_backend.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <new>
#include <stdexcept>
#include <system_error>

#include "gpusolver/build_info.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/omaha_sol.hpp"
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

// PL6w: one node instance's data for query_hands (pl6.md §10.3).
struct OmahaBackend::NodeData {
  // Key: the walk's nodes and dealt cards, and the strategies' iteration.
  std::vector<uint32_t> key;
  uint32_t iteration = 0;
  NodeRef at;
  NodeKind kind = NodeKind::kDecision;
  int actor = -1;
  Street street = Street::kFlop;
  std::vector<Card> board;
  std::array<std::vector<float>, 2> reach;
  api::StringVec actions;
  std::vector<float> strategy;  // actor: actions x hands
  double pot = 0;
  // Opened files' river nodes: the line's river root (its decision, board instance, reach, re-solved
  // subgame).
  uint32_t river_root = UINT32_MAX;
  std::array<std::vector<float>, 2> root_reach;
  std::shared_ptr<const RiverSubgame> sub;
  // Values, filled on demand (fill_values).
  bool ev_done = false, eq_done = false;
  std::array<std::vector<float>, 2> matchups, ev, equity;
  std::vector<float> action_ev;

  size_t bytes() const {
    size_t b = sizeof(NodeData) + key.size() * 4 + board.size() + strategy.size() * 4 + action_ev.size() * 4;
    for (int p = 0; p < 2; ++p)
      b += (reach[size_t(p)].size() + root_reach[size_t(p)].size() + matchups[size_t(p)].size() +
            ev[size_t(p)].size() + equity[size_t(p)].size()) *
           4;
    return b;
  }
};

OmahaBackend::OmahaBackend() = default;
OmahaBackend::~OmahaBackend() = default;

void OmahaBackend::build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) {
  if (loaded_) throw std::logic_error("an opened PLO solution cannot be rebuilt");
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
  make_navigator();
  measured_it_ = UINT32_MAX;
  have_ev_ = false;
}

void OmahaBackend::make_navigator() {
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
}

uint32_t OmahaBackend::cur_iteration() const {
  if (loaded_) return loaded_it_;
  return solver_ ? solver_->iterations() : 0;
}

uint64_t OmahaBackend::memory_bytes() const {
  uint64_t b = solver_ ? uint64_t(solver_->memory_bytes()) : 0;
  {
    std::lock_guard lk(sub_mu_);
    for (const auto& e : subs_) b += e.second->memory_bytes();
  }
  std::lock_guard lk(qh_mu_);  // PL6w: query_hands caches
  for (const auto& d : node_cache_) b += d->bytes();
  if (hq_cache_) b += hq_cache_->bytes();
  if (reval_.second) b += reval_.second->memory_bytes();
  if (ranks_.second) b += ranks_.second->memory_bytes();
  return b;
}

api::Capabilities OmahaBackend::capabilities() const {
  api::Capabilities c;
  c.exact_values = true;
  c.exploitability = true;
  c.node_locking = false;
  c.tree_editing = false;
  c.resumable = false;
  c.isomorphism = false;
  // PL5 (pl5.md §2.2): Standard when the strategies of every street are held, No rivers below a turn or flop root.
  c.save_modes = 0;
  if (tree_ && solver_) {
    bool rivers = true;
    for (uint32_t i = 0; i < tree_->size(); ++i)
      if (tree_->node(i).kind == NodeKind::kDecision && !solver_->stores(i)) rivers = false;
    if (rivers) c.save_modes |= 1u << uint32_t(api::SaveMode::kStandard);
    if (tree_->config().initial_street != Street::kRiver) c.save_modes |= 1u << uint32_t(api::SaveMode::kNoRivers);
  }
  c.variants = {std::string(variant_name(spot_.variant))};
  c.limits = {std::string(limit_name(spot_.tree.limit))};
  c.hand_tables = true;  // PL6w (pl6.md §10)
  return c;
}

std::string OmahaBackend::provenance_json() const {
  if (loaded_) return provenance_;
  std::string s =
      "{\"engine\":\"hu_postflop_omaha\",\"version\":" + json::quote(build_info()) +
      ",\"backend\":\"cpu\",\"options\":{\"memory_check\":" + (eopt_.memory_check ? "true" : "false") + "}";
  if (solver_) s += ",\"iterations\":" + std::to_string(solver_->iterations());
  return s + "}";
}

void OmahaBackend::set_performance(api::Performance perf, int32_t threads) {
  if (loaded_) return;  // a browse-only solver keeps one thread (re-solves use the open's count)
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

void OmahaBackend::iterate(uint32_t n) {
  if (loaded_) throw std::logic_error("an opened PLO solution cannot continue solving");
  solver_->iterate(int(n));
}

uint32_t OmahaBackend::iteration() const { return cur_iteration(); }

api::MetricVec OmahaBackend::measure() {
  if (loaded_) return metrics_;  // the saved solve's (summary/root)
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
  if (loaded_) return;  // root values come from the file (a browse-only solver cannot traverse)
  const OmahaRootValues rv = solver_->root_values();
  ev_ = rv.game_value;
  ev_it_ = solver_->iterations();
  have_ev_ = true;
}

// ---------------------------------------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------------------------------------

bool OmahaBackend::PathState::has_strategy(const OmahaSolver& s, const nav::Walk& w, size_t i) const {
  return i <= last_valid && (sub[i] != nullptr || s.stores(w.nodes[i]));
}

OmahaBackend::PathState OmahaBackend::path_state(const nav::Walk& w, bool resolve) const {
  PathState ps;
  ps.last_valid = w.size() - 1;
  ps.boards.assign(w.size(), 0);
  ps.reach.resize(w.size());
  ps.sub.resize(w.size());
  for (int p = 0; p < 2; ++p) ps.reach[0][size_t(p)] = solver_->hands(p).weights;
  for (size_t i = 0; i < w.size(); ++i) {
    const TreeNode& n = tree_->node(w.nodes[i]);
    // PL5: the first river decision of a No rivers solution's line roots a subgame solved again from the
    // reach here (pl5.md §3.4); the states below it read their strategies from that subgame.
    if (n.kind == NodeKind::kDecision && !ps.sub[i] && !solver_->stores(w.nodes[i]))
      ps.sub[i] = subgame(w.nodes[i], ps.boards[i], ps.reach[i], resolve);
    if (i + 1 == w.size()) break;
    if (n.kind == NodeKind::kDecision && !ps.has_strategy(*solver_, w, i)) {
      ps.last_valid = i;  // not re-solved: the reaches below are unknown
      break;
    }
    ps.reach[i + 1] = ps.reach[i];
    ps.boards[i + 1] = ps.boards[i];
    ps.sub[i + 1] = ps.sub[i];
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
      const std::vector<float> st = strategy_at(w, ps, i);
      auto& r = ps.reach[i + 1][size_t(p)];
      for (int h = 0; h < nh; ++h) r[size_t(h)] *= st[size_t(a) * size_t(nh) + size_t(h)];
    }
  }
  return ps;
}

std::vector<float> OmahaBackend::strategy_at(const nav::Walk& w, const PathState& ps, size_t i) const {
  const uint32_t node = w.nodes[i];
  if (ps.sub[i]) return ps.sub[i]->strategy(*tree_, node, solver_->num_hands(tree_->node(node).player));
  return solver_->average_strategy({node, ps.boards[i]});
}

std::shared_ptr<const RiverSubgame> OmahaBackend::subgame(uint32_t root, int board,
                                                          const std::array<std::vector<float>, 2>& reach,
                                                          bool resolve) const {
  // sub_mu_ guards the cache and the in-flight list only; the solve runs outside it (memory_bytes() and other
  // rivers' lookups do not wait for it). A second query of a river being solved waits for that solve.
  const std::pair<uint32_t, int> key{root, board};
  std::promise<std::shared_ptr<const RiverSubgame>> mine;
  {
    std::unique_lock lk(sub_mu_);
    for (auto it = subs_.begin(); it != subs_.end(); ++it)
      if (it->first == key) {
        subs_.splice(subs_.begin(), subs_, it);
        return subs_.front().second;
      }
    if (!resolve) return nullptr;  // reach-only queries never wait for a solve
    if (const auto f = inflight_.find(key); f != inflight_.end()) {
      const auto wait = f->second;
      lk.unlock();
      return wait.get();  // rethrows the solve's exception
    }
    inflight_.emplace(key, mine.get_future().share());
  }
  std::shared_ptr<const RiverSubgame> g;
  try {
    const BoardInstance& bi = solver_->board(Street::kRiver, board);
    const std::vector<Card> cards(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
    ResolveParams prm = open_opts_.resolve;
    prm.threads = open_opts_.threads;
    prm.qos = open_opts_.qos;
    g = resolve_river(*solver_, *tree_, root, cards, reach, prm);
  } catch (...) {
    {
      std::lock_guard lk(sub_mu_);
      inflight_.erase(key);
    }
    mine.set_exception(std::current_exception());
    throw;
  }
  {
    std::lock_guard lk(sub_mu_);
    subs_.emplace_front(key, g);
    while (subs_.size() > kSubgameCache) subs_.pop_back();
    inflight_.erase(key);
  }
  mine.set_value(g);
  return g;
}

std::shared_ptr<const RiverSubgame> OmahaBackend::river_subgame(const std::string& path) {
  api::Status st;
  const auto w = nav_->walk(path, st);
  if (!w) return nullptr;
  return path_state(*w, true).sub.back();
}

void OmahaBackend::fill_range_fields(const nav::Walk& w, const PathState& ps, const api::NodeQuery& q,
                                     api::NodeView& v) const {
  const size_t last = w.size() - 1;
  if (last > ps.last_valid) return;  // PL5: below a river not re-solved yet (no range fields)
  const TreeNode& n = tree_->node(w.nodes[last]);
  for (int s = 0; s < 2; ++s) {
    double combos = 0;
    for (float x : ps.reach[last][size_t(s)]) combos += x;
    v.seat_combos.push_back(combos);
  }
  if (n.kind == NodeKind::kDecision && (q.fields & api::kStrategy) && ps.has_strategy(*solver_, w, last)) {
    const int p = n.player, nh = solver_->num_hands(p), k = n.num_children;
    const std::vector<float> st = strategy_at(w, ps, last);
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
    v.values_stale = ev_it_ != cur_iteration() && !loaded_;
  }
}

void OmahaBackend::fill_line_freqs(const nav::Walk& w, const PathState& ps,
                                   std::vector<api::NodeHeader>& line) const {
  for (size_t i = 0; i < line.size() && i < w.size(); ++i) {
    const TreeNode& n = tree_->node(w.nodes[i]);
    if (n.kind != NodeKind::kDecision || !ps.has_strategy(*solver_, w, i)) continue;
    const int p = n.player, nh = solver_->num_hands(p);
    const std::vector<float> st = strategy_at(w, ps, i);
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
  if (const auto w = nav_->walk(path, st)) fill_line_freqs(*w, path_state(*w, true), r.nodes);
  return r;
}

// Root values on request (the hold'em engine's rule, nodeview.md §6): a query that does not allow stale
// values runs a value pass first when the last one is older than the solve.
void OmahaBackend::refresh_values(const api::NodeQuery& q) {
  if (loaded_) return;  // the file's values (pl5.md §3.2)
  if ((q.fields & api::kValues) && !q.allow_stale_values && (!have_ev_ || ev_it_ != solver_->iterations()))
    value_pass();
}

// Strategy and line-frequency queries re-solve the rivers they reach (a No rivers file); header and reach-only
// queries (outlines) use cached subgames only.
namespace {
bool needs_strategies(const api::NodeQuery& q) { return (q.fields & (api::kStrategy | api::kLineFreq)) != 0; }
}  // namespace

std::vector<double> OmahaBackend::line_freqs(const nav::Walk& w, const PathState& ps, bool all) const {
  std::vector<double> out(w.size(), -1.0);
  const size_t last = std::min(w.size() - 1, ps.last_valid);
  const double root = solver_->joint_reach_mass(ps.reach[0][0], ps.reach[0][1]);
  const int k = solver_->hands(0).k;
  double chance = 1;
  for (size_t i = 0; i <= last; ++i) {
    if (all || i + 1 == w.size()) {
      const double m = i == 0 ? root : solver_->joint_reach_mass(ps.reach[i][0], ps.reach[i][1]);
      out[i] = root > 0 ? m / root * chance : 0;
    }
    const TreeNode& n = tree_->node(w.nodes[i]);
    // A deal: one of the cards on neither the board nor either hand.
    if (n.kind == NodeKind::kChance)
      chance /= double(kNumCards - solver_->board(n.street, ps.boards[i]).num_cards - 2 * k);
  }
  return out;
}

api::NodeView OmahaBackend::node(const api::NodeQuery& q) {
  refresh_values(q);
  api::NodeView v = nav_->node(q, cur_iteration());
  if (!v.status.ok()) return v;
  api::Status st;
  if (const auto w = nav_->walk(q.path, st)) {
    const PathState ps = path_state(*w, needs_strategies(q));
    fill_range_fields(*w, ps, q, v);
    if (q.fields & api::kLineFreq) v.header.line_freq = line_freqs(*w, ps, false).back();
  }
  return v;
}

api::NavResult OmahaBackend::navigate(const api::NodeQuery& q) {
  refresh_values(q);
  api::NavResult r = nav_->navigate(q, cur_iteration());
  if (!r.status.ok()) return r;
  api::Status st;
  if (const auto w = nav_->walk(q.path, st)) {
    const PathState ps = path_state(*w, needs_strategies(q));
    fill_range_fields(*w, ps, q, r.node);
    fill_line_freqs(*w, ps, r.line);
    if (q.fields & api::kLineFreq) {
      const std::vector<double> f = line_freqs(*w, ps, q.with_line);
      for (size_t i = 0; i < r.line.size() && i < f.size(); ++i) r.line[i].line_freq = f[i];
      r.node.header.line_freq = f.back();
    }
  }
  return r;
}

api::ChanceView OmahaBackend::chance(const std::string& path) { return nav_->chance(path); }

// ---------------------------------------------------------------------------------------------------------
// PL6w: query_hands (docs/design/pl6.md §10)
// ---------------------------------------------------------------------------------------------------------

std::shared_ptr<OmahaBackend::NodeData> OmahaBackend::node_data(const nav::Walk& w, api::Status& out) {
  std::vector<uint32_t> key(w.nodes.begin(), w.nodes.end());
  for (const auto& st : w.steps)
    if (st.deal) key.push_back(0x10000u + st.solved);
  const uint32_t it = cur_iteration();
  {
    std::lock_guard lk(qh_mu_);
    for (auto e = node_cache_.begin(); e != node_cache_.end(); ++e)
      if ((*e)->key == key && (*e)->iteration == it) {
        node_cache_.splice(node_cache_.begin(), node_cache_, e);
        return node_cache_.front();
      }
  }
  // Strategies of a No rivers file's river are re-solved here, as node(kStrategy) does.
  const PathState ps = path_state(w, true);
  const size_t last = w.size() - 1;
  if (last > ps.last_valid) {
    out = {api::Code::kUnsupported, "the strategies above this node are not available", ""};
    return nullptr;
  }
  auto d = std::make_shared<NodeData>();
  d->key = std::move(key);
  d->iteration = it;
  const TreeNode& n = tree_->node(w.nodes[last]);
  d->at = {w.nodes[last], ps.boards[last]};
  d->kind = n.kind;
  d->street = n.street;
  const BoardInstance& bi = solver_->board(n.street, ps.boards[last]);
  d->board.assign(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
  d->reach = ps.reach[last];
  d->pot = double(tree_->pot(w.nodes[last]));
  if (n.kind == NodeKind::kDecision) {
    d->actor = n.player;
    for (int a = 0; a < n.num_children; ++a) d->actions.push_back(to_string(tree_->action(w.nodes[last], a)));
    d->strategy = strategy_at(w, ps, last);
  }
  if (loaded_ && n.street == Street::kRiver) {
    // The line's first river decision roots the river subtree a transient solver evaluates (pl6.md §10.3).
    for (size_t i = 0; i <= last; ++i) {
      const TreeNode& m = tree_->node(w.nodes[i]);
      if (m.street == Street::kRiver && m.kind == NodeKind::kDecision) {
        d->river_root = w.nodes[i];
        d->root_reach = ps.reach[i];
        d->sub = ps.sub[i];
        break;
      }
    }
  }
  std::lock_guard lk(qh_mu_);
  node_cache_.push_front(d);
  while (node_cache_.size() > kNodeCache) node_cache_.pop_back();
  return d;
}

std::shared_ptr<RiverEval> OmahaBackend::river_eval_for(const NodeData& d) {
  const std::pair<uint32_t, int> key{d.river_root, d.at.board};
  {
    std::lock_guard lk(qh_mu_);
    if (reval_.second && reval_.first == key) return reval_.second;
  }
  const std::shared_ptr<const RiverSubgame> sub = d.sub;
  auto strategy = [&](uint32_t node) -> std::vector<float> {
    const int nh = solver_->num_hands(tree_->node(node).player);
    if (sub) return sub->strategy(*tree_, node, nh);
    return solver_->average_strategy({node, d.at.board});
  };
  std::shared_ptr<RiverEval> e = river_eval(*solver_, *tree_, d.river_root, d.board, d.root_reach, strategy,
                                            open_opts_.threads, open_opts_.qos);
  std::lock_guard lk(qh_mu_);
  reval_ = {key, e};
  return e;
}

std::shared_ptr<const OmahaRiverRanks> OmahaBackend::river_ranks_for(const std::vector<Card>& board) {
  {
    std::lock_guard lk(qh_mu_);
    if (ranks_.second && ranks_.first == board) return ranks_.second;
  }
  std::shared_ptr<const OmahaRiverRanks> r = river_ranks(*solver_, board);
  std::lock_guard lk(qh_mu_);
  ranks_ = {board, r};
  return r;
}

void OmahaBackend::fill_values(NodeData& d, bool want_ev, bool want_eq) {
  std::array<std::vector<float>, 2> ev, eq, mu;
  std::vector<float> aev;
  bool ev_done = d.ev_done, eq_done = d.eq_done;
  const bool decision = d.kind == NodeKind::kDecision;
  if (!loaded_) {
    // A live solver walks the node's subtree (EVs at every node) and holds the rank tables (equity at river
    // and turn nodes; flop nodes: not served, pl6.md §10.6).
    if (want_ev && !ev_done) {
      OmahaNodeValues v = solver_->node_values(d.at, d.reach, decision);
      ev = std::move(v.ev);
      mu = std::move(v.matchups);
      aev = std::move(v.action_ev);
      ev_done = true;
    }
    if (want_eq && !eq_done) {
      if (d.street != Street::kFlop)
        for (int t = 0; t < 2; ++t) eq[size_t(t)] = solver_->node_equity(d.at, t, d.reach[size_t(1 - t)]);
      eq_done = true;
    }
  } else if ((want_ev && !ev_done) || (want_eq && !eq_done)) {
    // An opened file, river nodes only (pl6.md §10.3). Equity from the board's rank table (no solver); EVs
    // from a transient solver over the line's river subtree, or, at a showdown no river decision leads to (an
    // all-in before the river), from the showdown kernels directly.
    if (d.street == Street::kRiver) {
      if (want_eq && !eq_done) {
        const std::shared_ptr<const OmahaRiverRanks> rk = river_ranks_for(d.board);
        for (int t = 0; t < 2; ++t) eq[size_t(t)] = river_equity(*solver_, *rk, t, d.reach[size_t(1 - t)]);
      }
      if (want_ev && !ev_done) {
        OmahaNodeValues v;
        if (d.river_root != UINT32_MAX)
          v = river_eval_for(d)->values(d.at.node, d.reach, decision);
        else if (d.kind == NodeKind::kShowdown)
          v = showdown_values(*solver_, *tree_, d.at.node, *river_ranks_for(d.board), d.reach);
        ev = std::move(v.ev);
        mu = std::move(v.matchups);
        aev = std::move(v.action_ev);
      }
    }
    ev_done = ev_done || want_ev;
    eq_done = eq_done || want_eq;
  }
  // Matchups weight every value column; the kernels need no rank tables.
  if ((want_ev || want_eq) && mu[0].empty() && d.matchups[0].empty()) {
    TerminalScratch ts;
    const CardMask bm = mask_of(d.board);
    for (int t = 0; t < 2; ++t) {
      mu[size_t(t)].assign(size_t(solver_->num_hands(t)), 0.f);
      k_fold(solver_->subsets(), solver_->hands(t), solver_->hands(1 - t), t, bm,
             d.reach[size_t(1 - t)].data(), 1.0, mu[size_t(t)].data(), ts);
    }
  }
  std::lock_guard lk(qh_mu_);
  for (int t = 0; t < 2; ++t) {
    if (!ev[size_t(t)].empty()) d.ev[size_t(t)] = std::move(ev[size_t(t)]);
    if (!eq[size_t(t)].empty()) d.equity[size_t(t)] = std::move(eq[size_t(t)]);
    if (!mu[size_t(t)].empty() && d.matchups[size_t(t)].empty())
      d.matchups[size_t(t)] = std::move(mu[size_t(t)]);
  }
  if (!aev.empty()) d.action_ev = std::move(aev);
  d.ev_done = ev_done;
  d.eq_done = eq_done;
}

api::HandTablePage OmahaBackend::query_hands(const api::HandTableQuery& q) {
  api::HandTablePage page;
  auto fail = [&](api::Code c, std::string msg, std::string loc) {
    page.status = {c, std::move(msg), std::move(loc)};
    return page;
  };
  if (!nav_ || !solver_) return fail(api::Code::kStale, "no solution", "");
  if (q.seat < -1 || q.seat > 1)
    return fail(api::Code::kInvalidArgument, "seat must be -1 (the actor), 0 or 1", "seat");
  api::Status st;
  const auto w = nav_->walk(q.path, st);
  if (!w) {
    page.status = st;
    return page;
  }
  const TreeNode& n = tree_->node(w->nodes.back());
  int seat = q.seat;
  if (seat < 0) {
    if (n.kind != NodeKind::kDecision)
      return fail(api::Code::kInvalidArgument, "no seat acts at this node: name a seat (0 or 1)", "seat");
    seat = n.player;
  }
  // What the query reads (a filter that does not parse reads nothing; query_hands reports it): the selection
  // (within, filter, picks and the custom groups they name) and the rows (fields, sort, group keys). PL7e: with
  // `within_at` the selection reads the within_at node's values and the rows the target's.
  const int k = hole_cards(spot_.variant);
  const auto& cgs = q.custom_groups.empty() ? q.filter_spec.custom_groups : q.custom_groups;
  auto custom_reads = [&] {
    uint32_t r = 0;
    for (const auto& cg : cgs)
      if (!cg.expr.empty()) r |= check_hand_filter(k, cg.expr).reads;
    return r;
  };
  const std::string& fstr = q.filter.empty() ? q.filter_spec.expr : q.filter;
  uint32_t sel_reads = fstr.empty() ? 0u : check_hand_filter(k, fstr).reads;
  bool sel_eq = false, sel_ev = false, sel_custom = fstr.find('"') != std::string::npos;
  if (!q.within.empty()) {
    size_t pos = 0;
    while (pos <= q.within.size()) {
      const size_t sl = q.within.find('/', pos);
      const std::string_view seg(q.within.data() + pos,
                                 sl == std::string::npos ? q.within.size() - pos : sl - pos);
      if (seg.rfind("eq:", 0) == 0 || seg.rfind("eqq:", 0) == 0) sel_eq = true;
      if (seg.rfind("ev:", 0) == 0) sel_ev = true;
      if (seg.rfind("custom:", 0) == 0 || seg.rfind("custom1:", 0) == 0) sel_custom = true;
      if (sl == std::string::npos) break;
      pos = sl + 1;
    }
  }
  if (q.filter.empty()) {
    for (const auto& pk : q.filter_spec.picks) {
      if (pk.id.rfind("eq:", 0) == 0) sel_eq = true;
      if (pk.id.rfind("ev:", 0) == 0) sel_ev = true;
      if (pk.id.rfind("custom:", 0) == 0) sel_custom = true;
    }
  }
  if (sel_custom) sel_reads |= custom_reads();
  sel_eq |= (sel_reads & 2u) != 0;
  sel_ev |= (sel_reads & 4u) != 0;

  bool row_eq = false, row_ev = false, row_custom = false;
  // Only inspect active group_by keys (g0, and g1 when flattened) so trailing unused keys do not trigger values.
  const size_t active_g = std::min<size_t>(q.group_by.size(), q.flatten ? 2u : 1u);
  for (size_t gi = 0; gi < active_g; ++gi) {
    const std::string& g = q.group_by[gi];
    if (g.rfind("eq:", 0) == 0 || g.rfind("eqq:", 0) == 0) row_eq = true;
    if (g.rfind("ev:", 0) == 0) row_ev = true;
    if (g == "custom" || g == "custom1") row_custom = true;
  }
  if (row_custom) {
    const uint32_t r = custom_reads();
    row_eq |= (r & 2u) != 0;
    row_ev |= (r & 4u) != 0;
  }
  using F = api::HandTableField;
  auto asks = [&](F f) { return (q.fields & uint32_t(f)) != 0; };
  const std::string& sk = q.sort_key;
  const bool sort_ev = sk == "ev" || sk == "eqr" || sk.rfind("action_ev:", 0) == 0;
  const bool sort_eq = sk == "equity" || sk == "eqr";
  const bool want_blocks = asks(F::kBlocks);
  row_ev |= asks(F::kEv) || asks(F::kActionEv) || asks(F::kEqr) || sort_ev;
  row_eq |= asks(F::kEquity) || asks(F::kEqr) || sort_eq;
  const bool split = !q.within_at.empty();
  const bool want_ev = row_ev || (!split && sel_ev);
  const bool want_eq = row_eq || (!split && sel_eq);

  if (hands_key_[size_t(seat)] == 0) {  // PL6's list key (hashed once per seat)
    const HandSet& hs = solver_->hands(seat);
    uint64_t h = 1469598103934665603ull ^ uint64_t(hs.k);
    for (const HandIndex id : hs.ids) h = (h ^ id) * 1099511628211ull;
    hands_key_[size_t(seat)] = h ? h : 1;
  }
  // One node's view of `seat` (its arrays live in `d`, which the node cache may share).
  auto make_view = [&](const nav::Walk& wk, bool ev, bool eq, bool blocks, std::shared_ptr<NodeData>& d,
                       HandQueryView& v) -> bool {
    d = node_data(wk, st);
    if (!d) return false;
    if (ev || eq) fill_values(*d, ev, eq);
    v.variant = spot_.variant;
    v.board = d->board;
    v.hands = &solver_->hands(seat);
    v.hands_key = hands_key_[size_t(seat)];
    v.reach = d->reach[size_t(seat)];
    if (ev || eq || blocks) {
      v.matchups = d->matchups[size_t(seat)];
      const int opp = 1 - seat;
      double opp_tot = 0.0;
      for (float r : d->reach[size_t(opp)]) opp_tot += double(r);
      v.opp_total_reach = opp_tot;
    }
    if (d->kind == NodeKind::kDecision && seat == d->actor) {
      v.actions = d->actions;
      v.strategy = d->strategy;
      if (ev) v.action_ev = d->action_ev;
    }
    if (ev) v.ev = d->ev[size_t(seat)];
    if (eq) v.equity = d->equity[size_t(seat)];
    v.pot = d->pot;
    {
      const uint32_t it_tag = loaded_ ? ev_it_ : d->iteration;
      uint64_t vk = 1469598103934665603ull;
      auto mix = [&](uint64_t x) { vk = (vk ^ x) * 1099511628211ull; };
      mix(uint64_t(wk.nodes.back()));
      for (const Card c : d->board) mix(uint64_t(c) + 1);
      mix(uint64_t(seat));
      mix(uint64_t(it_tag));
      v.values_key = vk ? vk : 1;
    }
    return true;
  };

  std::shared_ptr<NodeData> d;
  HandQueryView v;
  if (!make_view(*w, want_ev, want_eq, want_blocks, d, v)) {
    st.location = q.path;
    page.status = st;
    return page;
  }
  {
    std::lock_guard lk(qh_mu_);
    if (!hq_cache_) hq_cache_ = std::make_unique<HandQueryCache>();
  }
  if (split) {  // PL7e: the group is selected at the within_at node
    const auto ww = nav_->walk(q.within_at, st);
    if (!ww) {
      st.location = "within_at";
      page.status = st;
      return page;
    }
    std::shared_ptr<NodeData> wd;
    HandQueryView wv;
    if (!make_view(*ww, sel_ev, sel_eq, false, wd, wv)) {
      st.location = "within_at";
      page.status = st;
      return page;
    }
    page = gs::query_hands(v, wv, q, *hq_cache_);
  } else {
    page = gs::query_hands(v, q, *hq_cache_);
  }
  // At least 1 with EVs (a job built but not run serves the uniform profile's; NodeView's convention).
  if (page.status.ok() && !v.ev.empty())
    page.values_iteration = std::max<uint32_t>(1, loaded_ ? ev_it_ : d->iteration);
  return page;
}

// ---------------------------------------------------------------------------------------------------------
// PL5: saves (pl5.md §2.2, §3.1)
// ---------------------------------------------------------------------------------------------------------

namespace {

bool same_file(const std::string& a, const std::string& b) {
  std::error_code ec;
  const bool eq = std::filesystem::equivalent(a, b, ec);
  return !ec && eq;
}

std::string str_member(const solfile::json::Value& o, const char* key) {
  const solfile::json::Value* v = o.find(key);
  return v && v->is_string() ? v->as_string() : std::string();
}

}  // namespace

api::SaveResult OmahaBackend::save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) {
  api::SaveResult r;
  if (!solver_ || !tree_) {
    r.status = {api::Code::kInvalidArgument, "nothing to save: no solve", ""};
    return r;
  }
  const bool river_root = tree_->config().initial_street == Street::kRiver;
  if (mode == api::SaveMode::kFull) {
    r.status = {api::Code::kUnsupported,
                "Full saves (continuing a solve) are not available for PLO solutions; save Standard or No rivers",
                ""};
    return r;
  }
  if (mode != api::SaveMode::kStandard && mode != api::SaveMode::kNoRivers) {
    r.status = {api::Code::kUnsupported, "this save mode is not available for PLO solutions; save Standard or No rivers",
                ""};
    return r;
  }
  if (mode == api::SaveMode::kNoRivers && river_root) {
    r.status = {api::Code::kUnsupported, "a river root has no rivers to leave out: save Standard", ""};
    return r;
  }
  if (!(capabilities().save_modes & (1u << uint32_t(mode)))) {
    r.status = {api::Code::kUnsupported,
                "this solution has no river strategies (it was saved No rivers): save it No rivers", ""};
    return r;
  }
  try {
    solfile::OmahaSaveInput in;
    in.solver = solver_.get();
    in.spot_json = spot_json_;
    in.spot_key = spot_key_;
    in.rivers = mode == api::SaveMode::kStandard;
    if (loaded_) {
      // Save As of an opened file: its spot key, provenance and summary/root, a new solution id recording the
      // opened one as the parent (as the hold'em loader, E7c).
      in.solution_id = ctx.solution_id.empty() ? solution_id_ : ctx.solution_id;
      in.provenance_json = in.solution_id != solution_id_ && !solution_id_.empty()
                               ? solfile::with_parent(provenance_, solution_id_)
                               : provenance_;
      in.summary_root_json = summary_root_;
      if (!tree_provenance_.empty()) in.optional.push_back({"tree_provenance", "json", "", tree_provenance_});
    } else {
      in.solution_id = ctx.solution_id;
      const std::string opts = std::string("{\"memory_check\":") + (eopt_.memory_check ? "true" : "false") + "}";
      solfile::json::Value prov =
          solfile::json::parse(solfile::make_provenance(ctx.progress, "cpu", opts, solver_->iterations()));
      prov.set("engine", solfile::json::Value::string(spot::kOmahaEngineId));
      in.provenance_json = solfile::json::canonical(prov);
      // summary/root (gsol_format.md §4.5) from the last measurement and value pass when they are current.
      const uint32_t it = solver_->iterations();
      if (measured_it_ != it) (void)measure();
      if (!have_ev_ || ev_it_ != it) value_pass();
      const double pot = double(tree_->config().starting_pot);
      solfile::OmahaSummary sm;
      sm.ev = ev_;
      sm.mes = {br_[0] + 0.5 * pot, br_[1] + 0.5 * pot};
      sm.exploitability_chips = expl_chips_;
      sm.exploitability_pct = 100.0 * expl_chips_ / pot;
      sm.iteration = it;
      in.summary_root_json = solfile::omaha_summary_json(sm);
      if (tree_->has_provenance()) {
        std::string tp = solfile::tree_provenance_section(*tree_);
        if (!tp.empty()) in.optional.push_back({"tree_provenance", "json", "", std::move(tp)});
      }
    }
    r = solfile::save_omaha(file, in);
    // Saved over the opened file itself: the backend now describes the new file.
    if (r.status.ok() && loaded_ && same_file(file, file_)) {
      try {
        const solfile::FileInfo fresh = solfile::read_omaha_info(file_);
        solution_id_ = str_member(fresh.header, "solution_id");
        if (const solfile::json::Value* p = fresh.header.find("provenance"); p && p->is_object())
          provenance_ = solfile::json::canonical(*p);
      } catch (const std::exception&) {  // the save itself succeeded
      }
    }
  } catch (const std::bad_alloc&) {
    r = {};
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const std::exception& e) {
    r = {};
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}

// ---------------------------------------------------------------------------------------------------------
// PL5: opened files (pl5.md §3.2, §3.3)
// ---------------------------------------------------------------------------------------------------------

namespace {

// The stored spot of a hu_postflop_omaha file, checked as a build checks it.
spot::CheckResult stored_spot(const solfile::FileInfo& fi, std::string& canonical) {
  const solfile::json::Value* sp = fi.header.find("spot");
  if (!sp || !sp->is_object()) throw solfile::FormatError("gs.sol: header has no spot");
  canonical = solfile::json::canonical(*sp);
  spot::CheckResult r = spot::check(canonical);
  if (const api::Diagnostic* e = r.first_error())
    throw solfile::FormatError("gs.sol: stored spot: " + e->pointer + ": " + e->message);
  if (!r.hu || r.hu->variant == Variant::kNlhe)
    throw solfile::FormatError("gs.sol: the stored spot of a hu_postflop_omaha file is not a PLO spot");
  const std::string hs = str_member(fi.header["layout"]["hand_space"], "variant");
  if (hs != variant_name(r.hu->variant))
    throw solfile::FormatError("gs.sol: layout.hand_space names " + hs + ", the stored spot " +
                               std::string(variant_name(r.hu->variant)));
  return r;
}

uint64_t open_bytes_of(const ActionTree& tree, const std::array<int, 2>& n, Variant v, bool rivers) {
  return uint64_t(OmahaSolver::estimate_browse_bytes(tree, n, hole_cards(v), rivers)) +
         uint64_t(n[0] + n[1]) * 72;  // the hand sets and their construction (spot::omaha_memory's inputs)
}

}  // namespace

uint64_t OmahaBackend::open_bytes(const std::string& path) {
  const solfile::FileInfo fi = solfile::read_omaha_info(path);
  std::string canonical;
  const spot::CheckResult r = stored_spot(fi, canonical);
  const ActionTree tree = solfile::load_stored_tree(fi, r.hu->tree);
  return open_bytes_of(tree, solfile::omaha_hand_counts_of(fi), r.hu->variant, solfile::omaha_rivers_stored(fi));
}

void OmahaBackend::open_file(const std::string& path, const OpenOptions& o) {
  if (solver_ || loaded_) throw std::logic_error("OmahaBackend::open_file: not a fresh backend");
  solfile::FileInfo fi = solfile::read_omaha_info(path);
  const bool rivers = solfile::omaha_rivers_stored(fi);
  std::string canonical;
  const spot::CheckResult r = stored_spot(fi, canonical);
  spot_ = *r.hu;
  spot_json_ = canonical;
  spot_key_ = str_member(fi.header, "spot_key");
  if (spot_key_.empty()) spot_key_ = r.spot_key;
  solution_id_ = str_member(fi.header, "solution_id");
  if (const solfile::json::Value* p = fi.header.find("provenance"); p && p->is_object())
    provenance_ = solfile::json::canonical(*p);
  else
    provenance_ = "{}";

  // The stored tree (fingerprint and structure checked), its optional size provenance.
  tree_ = std::make_unique<ActionTree>(solfile::load_stored_tree(fi, spot_.tree));
  if (const solfile::SectionRef* tp = fi.find("tree_provenance")) {
    tree_provenance_ = solfile::read_section(fi, *tp);
    solfile::load_tree_provenance(tree_provenance_, *tree_);
  }

  // The memory check before anything large is allocated.
  const std::array<int, 2> n = solfile::omaha_hand_counts_of(fi);
  const uint64_t need = open_bytes_of(*tree_, n, spot_.variant, rivers);
  const uint64_t avail = o.available_bytes > 0 ? o.available_bytes : platform::available_memory_bytes();
  if (need > avail)
    throw BuildError(api::Code::kOutOfMemory,
                     "opening this solution needs " + gb(need) + " of memory, " + gb(avail) + " is available");

  std::array<HandSet, 2> hands;
  try {
    hands = spot::omaha_hand_sets(spot_);
  } catch (const spot::SpotError& e) {
    throw solfile::FormatError("gs.sol: stored spot: " + e.pointer + ": " + e.what());
  }
  solfile::verify_omaha_hands(fi, hands);
  OmahaSolverOptions so;
  so.browse_only = true;
  so.store_rivers = rivers;
  so.qos = o.qos;
  solver_ = std::make_unique<OmahaSolver>(*tree_, spot_.board, std::move(hands), spot_.variant, so);
  solfile::verify_omaha_boards(fi, *solver_);
  solfile::load_omaha_strategies(fi, *solver_);

  // Metrics and root EVs: the saved solve's (summary/root).
  summary_root_ = solfile::read_section(fi, *fi.find("summary/root"));
  try {
    const solfile::json::Value sm = solfile::json::parse(summary_root_);
    const int64_t it = sm["iteration"].as_int("summary/root.iteration");
    if (it < 0 || it > int64_t(UINT32_MAX)) throw solfile::FormatError("gs.sol: bad summary/root iteration");
    loaded_it_ = uint32_t(it);
    for (const auto& [k, v] : sm.as_object()) {
      if (k == "ev" || k == "mes") {
        const auto& a = v.as_array(k);
        if (a.size() != 2) throw solfile::FormatError("gs.sol: summary/root." + k + " needs 2 values");
        for (size_t s = 0; s < 2; ++s)
          metrics_.push_back({(k == "ev" ? "ev_seat" : "mes_seat") + std::to_string(s), a[s].as_number(k), loaded_it_});
        if (k == "ev") ev_ = {a[0].as_number(k), a[1].as_number(k)};
      } else if (k == "exploitability_chips" || k == "exploitability_pct") {
        metrics_.push_back({k, v.as_number(k), loaded_it_});
      }
    }
    if (!sm.find("ev")) throw solfile::FormatError("gs.sol: summary/root has no ev");
  } catch (const solfile::json::ParseError& e) {
    throw solfile::FormatError(std::string("gs.sol: summary/root: ") + e.what());
  } catch (const std::invalid_argument& e) {
    throw solfile::FormatError(std::string("gs.sol: summary/root: ") + e.what());
  }
  // The values carry the solve's iteration (at least 1: 0 means "no pass yet", nodeview.md §6).
  have_ev_ = true;
  ev_it_ = std::max<uint32_t>(1, loaded_it_);
  open_opts_ = o;
  file_ = path;
  loaded_ = true;
  make_navigator();
}

std::unique_ptr<SolveBackend> open_omaha_solution(const std::string& path, api::Status& out,
                                                  const OmahaBackend::OpenOptions& o) {
  out = {};
  try {
    auto b = std::make_unique<OmahaBackend>();
    b->open_file(path, o);
    return b;
  } catch (const solfile::FormatError& e) {
    out = {api::Code::kFormat, e.what(), ""};
  } catch (const BuildError& e) {
    out = {e.code(), e.what(), ""};
  } catch (const std::bad_alloc&) {
    out = {api::Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const std::domain_error& e) {
    out = {api::Code::kUnsupported, e.what(), ""};
  } catch (const std::invalid_argument& e) {  // tree config / header field types
    out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const std::exception& e) {  // read_container's I/O errors
    out = {api::Code::kIo, e.what(), ""};
  } catch (...) {
    out = {api::Code::kInternal, "solution_open failed", ""};
  }
  return nullptr;
}

}  // namespace gs::session
