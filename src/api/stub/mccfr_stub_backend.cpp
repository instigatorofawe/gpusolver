// nlhe_mccfr_stub: the SolveBackend over McTree (docs/design/mccfr.md §9). Synthetic data, real tree.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <thread>

#include <nlohmann/json.hpp>

#include "api/node_flags.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "spot/spot.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"

namespace gs::api::stub {

namespace {

using session::BuildRequest;
using session::PathResolution;
using session::SaveContext;

uint64_t mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}
double unit(uint64_t h) { return double(h >> 11) * (1.0 / 9007199254740992.0); }
uint64_t hash_str(const std::string& s) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
  return h;
}

constexpr uint32_t kTraversalsPerIteration = 16384;  // per seat (mccfr.md §4: one iterate() = T per seat)

// engine_json of nlhe_mccfr (mccfr.md §6), as EngineInfo.options_schema_json.
const char* kOptionsSchema =
    R"({"$schema":"https://json-schema.org/draft/2020-12/schema","title":"nlhe_mccfr engine options",)"
    R"("type":"object","properties":{"mode":{"enum":["hogwild","deterministic"],"default":"hogwild"},)"
    R"("seed":{"type":"integer","minimum":0,"default":1},"batch":{"type":"integer","minimum":1,"default":1024},)"
    R"("traversals_per_iteration":{"type":"integer","minimum":1,"default":16384},)"
    R"("discount":{"type":"object","properties":{"kind":{"enum":["linear","none"]},"epoch_iterations":{"type":"integer","minimum":1,)"
    R"("description":"a multiple of traversals_per_iteration; default 1 round without flop roots, else 64 rounds"},"until":{"type":["number","null"]}}},)"
    R"("average":{"type":"object","properties":{"preflop":{"enum":["pass","swa"]},"postflop":{"enum":["swa","pass"]},)"
    R"("pass_every":{"type":"integer","minimum":1,"description":"a multiple of traversals_per_iteration; default 1 round"}}},)"
    R"("pruning":{"type":"object"},"buckets":{"type":"object"},"abstraction":{"type":"object"},)"
    R"("precision":{"type":"object","properties":{"regret":{"enum":["f32"]},"average":{"enum":["f64","f32"]}}},)"
    R"("terminal_model":{"enum":["true_game","independent_classes"],"default":"true_game"},)"
    R"("checkpoint_every_s":{"type":"number","minimum":0,"default":1800}}})";

// A gs.spot/1 or gs.spotdoc/1 (or a gs.spotdoc/2 holding a gs.spot/1): every entry point answers kFormat with
// the older-version message (MC0b), the stub too.
bool legacy_spot(const std::string& text) {
  const nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return false;
  auto schema = [](const nlohmann::json& o) {
    const auto it = o.find("schema");
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
  };
  const std::string s = schema(j);
  if (s == "gs.spot/1" || s == "gs.spotdoc/1") return true;
  const auto sp = j.find("spot");
  return s == "gs.spotdoc/2" && sp != j.end() && sp->is_object() && schema(*sp) == "gs.spot/1";
}

class McStubBackend final : public session::SolveBackend {
 public:
  explicit McStubBackend(McStubOptions o) : opts_(o) {}

  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    set_phase("tree");
    if (legacy_spot(req.spot_json)) throw session::BuildError(Code::kFormat, spot::kLegacySpotMessage);
    tree_ = std::make_unique<McTree>(parse_mc_spot(req.spot_json));
    const auto& c = tree_->counts();
    char buf[240];
    std::snprintf(buf, sizeof buf,
                  "Building tree... %d seats: %lld decision nodes, %lld actions, %lld fold / %lld all-in terminals, "
                  "%lld flop roots",
                  tree_->spot().n, (long long)c.decisions, (long long)c.actions, (long long)c.fold_terminals,
                  (long long)c.allin_terminals, (long long)c.flop_roots);
    log(buf);
    set_phase("allocating");
    // What the engine would allocate: f32 regrets + f64 averages per infoset-action (mccfr.md §5).
    memory_ = uint64_t(c.actions) * uint64_t(kNumClasses) * 12u;
    deterministic_ = false;
    if (!req.options.engine_json.empty()) {
      const nlohmann::json o =
          nlohmann::json::parse(req.options.engine_json, nullptr, /*allow_exceptions=*/false);
      if (!o.is_object()) throw std::invalid_argument("engine options are not a JSON object (engine_json)");
      deterministic_ = o.value("mode", "hogwild") == "deterministic";
    }
    spot_json_ = req.spot_json.empty() ? default_mc_spot_json() : req.spot_json;
  }
  std::string backend_name() const override { return "cpu (stub)"; }
  uint64_t memory_bytes() const override { return memory_; }
  Capabilities capabilities() const override {
    Capabilities c = mccfr_stub_engine_info().caps;
    c.resumable = false;  // the stub cannot save
    c.save_modes = 0;
    c.node_locking = false;  // nor lock: its lock calls answer kUnsupported (the real engine's live jobs can)
    return c;
  }
  std::string spot_json() const override { return spot_json_; }
  std::string provenance_json() const override {
    return std::string(R"({"engine":"nlhe_mccfr","version":"stub","mode":")") +
           (deterministic_ ? "deterministic" : "hogwild") + R"(","seed":1,"threads":)" + std::to_string(threads_) +
           R"(,"iterations":)" + std::to_string(iteration_) + "}";
  }

  void set_performance(Performance, int32_t threads) override { threads_ = threads > 0 ? threads : 12; }
  int32_t threads() const override { return threads_; }
  void iterate(uint32_t n) override {
    if (opts_.ms_per_iteration > 0)
      std::this_thread::sleep_for(std::chrono::microseconds(int64_t(opts_.ms_per_iteration * 1000 * n)));
    iteration_ += n;
  }
  uint32_t iteration() const override { return iteration_; }
  MetricVec measure() override {
    const int n = tree_->spot().n;
    MetricVec m;
    m.push_back({"avg_pos_regret_mbb", 2000.0 / std::sqrt(double(iteration_) + 1.0), iteration_});
    m.push_back({"samples", double(iteration_) * kTraversalsPerIteration * n, iteration_});
    m.push_back({"pruned_pct", 0.0, iteration_});
    // Zero-sum seat EVs (mbb/hand) that settle with the iterations: blinds lose, late seats win.
    std::vector<double> ev(static_cast<size_t>(n));
    double mean = 0;
    for (int s = 0; s < n; ++s) {
      ev[size_t(s)] = 150.0 * s - (s < 2 && n > 2 ? 400.0 * (2 - s) : 0.0);
      mean += ev[size_t(s)] / n;
    }
    const double settle = 1.0 + 4.0 / (1.0 + std::sqrt(double(iteration_)));
    for (int s = 0; s < n; ++s)
      m.push_back({"ev_seat" + std::to_string(s), (ev[size_t(s)] - mean) * settle, iteration_});
    return m;
  }
  std::string primary_metric() const override { return "avg_pos_regret_mbb"; }

  void value_pass() override { values_iteration_ = iteration_; }
  uint32_t values_iteration() const override { return values_iteration_; }

  PathResolution resolve(const std::string& path) override {
    PathResolution r;
    const auto ids = tree_->walk(path, r.status);
    if (ids.empty()) return r;
    r.display_path = r.resolved_path = tree_->node(ids.back()).path;
    return r;
  }
  LineResult line(const std::string& path) override {
    LineResult r;
    const auto ids = tree_->walk(path, r.status);
    for (size_t i = 0; i < ids.size(); ++i) r.nodes.push_back(header(ids, i, false));
    return r;
  }
  NodeView node(const NodeQuery& q) override {
    NodeView v;
    const auto ids = tree_->walk(q.path, v.status);
    if (ids.empty()) return v;
    fill(ids, q, v);
    return v;
  }
  NavResult navigate(const NodeQuery& q) override {
    NavResult r;
    const auto ids = tree_->walk(q.path, r.status);
    if (ids.empty()) return r;
    if (q.with_line)
      for (size_t i = 0; i < ids.size(); ++i) r.line.push_back(header(ids, i, (q.fields & kLineFreq) != 0));
    fill(ids, q, r.node);
    return r;
  }
  ChanceView chance(const std::string& path) override {
    ChanceView v;
    const auto ids = tree_->walk(path, v.status);
    if (ids.empty()) return v;
    const McNode& nd = tree_->node(ids.back());
    v.path = nd.path;
    if (nd.kind != McKind::kFlop) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    detail::flop_chance(v, flop_state(nd));  // UA1: the stub has no postflop, so no flop is offered
    return v;
  }
  std::string canonical_path(const std::string& any_form, Status& out) override {
    std::string p = any_form;
    const std::string scheme = "isolver://open?";
    if (p.rfind(scheme, 0) == 0) {
      const size_t k = p.find("path=");
      p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
    }
    if (p.rfind("r:", 0) == 0) {  // C4 addendum: no Pio form for preflop-rooted trees
      out = {Code::kUnsupported, "Pio node ids do not exist for preflop-rooted spots", p};
      return {};
    }
    const auto ids = tree_->walk(p, out);
    return ids.empty() ? std::string() : tree_->node(ids.back()).path;
  }
  SaveResult save(const std::string&, SaveMode, const SaveContext&) override {
    SaveResult r;
    r.status = {Code::kUnsupported, "gs.sol/2 blueprints are written by the nlhe_mccfr engine (MC6), not the stub", ""};
    return r;
  }

 private:
  // UA1: a flop root of the stub never goes on (the M2 shape): multiway pots end at equity, heads-up ones have
  // no postflop in this solution.
  static PostflopState flop_state(const McNode& nd) {
    return nd.live() > 2 ? PostflopState::kMultiway : PostflopState::kNoPostflop;
  }
  // Class strategy at a decision node: hash targets that the iteration count blends in from uniform.
  void strategy(const McNode& nd, int cls, std::vector<float>& out) const {
    const int n = int(nd.actions.size());
    out.resize(size_t(n));
    const uint64_t h = hash_str(nd.path);
    const double mix = double(iteration_) / (double(iteration_) + 30.0);
    double total = 0;
    for (int a = 0; a < n; ++a) {
      const double base = unit(mix64(h ^ (uint64_t(cls) << 8) ^ uint64_t(a)));
      out[size_t(a)] = float(std::pow(base, 3.0) + 1e-3);
      total += out[size_t(a)];
    }
    for (int a = 0; a < n; ++a) out[size_t(a)] = float((1.0 - mix) / n + mix * out[size_t(a)] / total);
  }
  // Reach of `seat` per combo at ids[upto]: range weight x own strategy along the path.
  std::vector<float> reach(const std::vector<int32_t>& ids, size_t upto, int seat) const {
    const auto& w = tree_->spot().weights[size_t(seat)];
    std::vector<float> r(w.begin(), w.end());
    std::vector<float> s;
    for (size_t i = 0; i < upto; ++i) {
      const McNode& nd = tree_->node(ids[i]);
      if (nd.kind != McKind::kDecision || nd.actor != seat) continue;
      const int taken = tree_->node(ids[i + 1]).index_in_parent;
      for (int cls = 0; cls < kNumClasses; ++cls) {
        strategy(nd, cls, s);
        for (int c : class_combos(cls)) r[size_t(c)] *= s[size_t(taken)];
      }
    }
    return r;
  }
  static const std::vector<int>& class_combos(int cls) {
    static const std::vector<std::vector<int>> t = [] {
      std::vector<std::vector<int>> v(kNumClasses);
      for (int c = 0; c < kNumCombos; ++c) v[size_t(hand_class_of_combo(c))].push_back(c);
      return v;
    }();
    return t[size_t(cls)];
  }
  std::vector<double> action_freq(const McNode& nd, const std::vector<float>& r) const {
    std::vector<double> f(nd.actions.size(), 0.0);
    double tot = 0;
    std::vector<float> s;
    for (int cls = 0; cls < kNumClasses; ++cls) {
      double w = 0;
      for (int c : class_combos(cls)) w += r[size_t(c)];
      if (w == 0) continue;
      strategy(nd, cls, s);
      for (size_t a = 0; a < f.size(); ++a) f[a] += w * s[a];
      tot += w;
    }
    for (double& x : f) x = tot > 0 ? x / tot : 0;
    return f;
  }

  NodeHeader header(const std::vector<int32_t>& ids, size_t i, bool line_freq) const {
    const McNode& nd = tree_->node(ids[i]);
    NodeHeader h;
    h.path = nd.path;
    h.kind = nd.kind == McKind::kDecision ? NodeKind::kDecision
             : nd.kind == McKind::kFold   ? NodeKind::kTerminalFold
             : nd.kind == McKind::kFlop   ? NodeKind::kChance
                                          : NodeKind::kTerminalShowdown;
    h.street = Street::kPreflop;
    h.actor = nd.kind == McKind::kDecision ? nd.actor : -1;
    h.pot = nd.pot();
    for (size_t s = 0; s < nd.commit.size(); ++s) {
      h.stacks.push_back(nd.behind[s]);
      h.committed.push_back(nd.commit[s] + nd.dead[s]);
    }
    if (nd.kind == McKind::kDecision) {
      h.actions = nd.actions;
      h.action_freq = action_freq(nd, reach(ids, i, nd.actor));
      if (i + 1 < ids.size()) h.taken = tree_->node(ids[i + 1]).index_in_parent;
    }
    if (line_freq) {
      double f = 1;
      for (size_t k = 0; k < i; ++k) {
        const McNode& p = tree_->node(ids[k]);
        f *= action_freq(p, reach(ids, k, p.actor))[size_t(tree_->node(ids[k + 1]).index_in_parent)];
      }
      h.line_freq = f;
    }
    return h;
  }

  void fill(const std::vector<int32_t>& ids, const NodeQuery& q, NodeView& v) const {
    const size_t last = ids.size() - 1;
    const McNode& nd = tree_->node(ids[last]);
    const McSpot& sp = tree_->spot();
    const int n = sp.n;
    v.header = header(ids, last, (q.fields & kLineFreq) != 0);
    for (int s = 0; s < n; ++s) v.seats.push_back({s, sp.ids[size_t(s)], sp.positions[size_t(s)]});
    v.resolved_path = nd.path;
    v.iteration = iteration_;
    v.values_iteration = values_iteration_;
    v.values_stale = values_iteration_ < iteration_;
    v.values_estimated = true;  // a sampled engine's values are estimates (C1 addendum, mccfr.md §7)
    if (nd.kind == McKind::kFlop) {  // UA1 (gui_contracts.md §4.15): every seat still in, and why it ends here
      for (int s = 0; s < n; ++s)
        if (!nd.folded[size_t(s)]) v.live_seats.push_back(s);
      detail::set_postflop(v.flags, flop_state(nd));
    }
    std::vector<float> rch(size_t(n) * kNumCombos);
    v.present.assign(size_t(n) * kNumCombos, 0);
    for (int s = 0; s < n; ++s) {
      const auto r = reach(ids, last, s);
      std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(s) * kNumCombos);
      for (int c = 0; c < kNumCombos; ++c) v.present[size_t(s) * kNumCombos + size_t(c)] = r[size_t(c)] > 0;
    }
    if (q.fields & kReach) v.reach = rch;
    const int A = int(nd.actions.size());
    std::vector<float> strat;
    if (A > 0) {
      strat.assign(size_t(A) * kNumCombos, 0.f);
      std::vector<float> s;
      for (int cls = 0; cls < kNumClasses; ++cls) {
        strategy(nd, cls, s);
        for (int c : class_combos(cls))
          if (v.present[size_t(nd.actor) * kNumCombos + size_t(c)])
            for (int a = 0; a < A; ++a) strat[size_t(a) * kNumCombos + size_t(c)] = s[size_t(a)];
      }
      if (q.fields & kStrategy) v.strategy = strat;
    }
    // Values (Pio convention, nodeview.md §5): chips won from the pot as it stands; folded seats 0.
    const bool have_values = values_iteration_ > 0;
    const double pot = double(nd.pot());
    const int live = nd.live();
    const uint64_t nh = hash_str(nd.path);
    std::vector<float> eq(size_t(n) * kNumCombos, 0.f), ev(size_t(n) * kNumCombos, 0.f);
    for (int s = 0; s < n; ++s) {
      if (nd.folded[size_t(s)]) continue;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(s) * kNumCombos + size_t(c);
        if (!v.present[i]) continue;
        const int cls = hand_class_of_combo(c);
        const double strength = 1.0 - double(cls % 13) / 13.0 * 0.6 - double(cls / 13) / 13.0 * 0.3;
        const double e = std::clamp((0.5 * strength + 0.5 * unit(mix64(uint64_t(cls) * 31 ^ uint64_t(s)))) * 2.0 / live,
                                    0.02, 0.98);
        eq[i] = float(e);
        ev[i] = float(pot * e * (0.85 + 0.3 * unit(mix64(nh ^ uint64_t(cls) * 17 ^ uint64_t(s)))));
      }
    }
    if (have_values && (q.fields & kValues)) v.ev = ev;
    if (have_values && (q.fields & kEquity)) v.equity = eq;
    std::vector<float> aev;
    if (A > 0 && have_values) {
      aev.assign(size_t(A) * kNumCombos, 0.f);
      for (int a = 0; a < A; ++a)
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(nd.actor) * kNumCombos + size_t(c);
          if (!v.present[i]) continue;
          aev[size_t(a) * kNumCombos + size_t(c)] =
              nd.actions[size_t(a)].kind == ActionKind::kFold
                  ? 0.f
                  : float(ev[i] * (0.9 + 0.2 * unit(mix64(uint64_t(a) * 131 ^ uint64_t(c) ^ nh))));
        }
      if (q.fields & kActionValues) v.action_ev = aev;
    }
    // Range level, weighted by reach alone (multiway sources have no matchup weights; mccfr.md §7).
    for (int s = 0; s < n; ++s) {
      double combos = 0, evs = 0, eqs = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(s) * kNumCombos + size_t(c);
        combos += rch[i];
        evs += double(rch[i]) * ev[i];
        eqs += double(rch[i]) * eq[i];
      }
      v.seat_combos.push_back(combos);
      if (have_values) {
        v.seat_ev.push_back(combos > 0 ? evs / combos : 0);
        v.seat_equity.push_back(combos > 0 ? eqs / combos : 0);
      }
    }
    if (A > 0) {
      const double tot = v.seat_combos[size_t(nd.actor)];
      for (int a = 0; a < A; ++a) {
        double cmb = 0, evsum = 0;
        for (int c = 0; c < kNumCombos; ++c) {
          const size_t i = size_t(nd.actor) * kNumCombos + size_t(c);
          const double w = double(rch[i]) * strat[size_t(a) * kNumCombos + size_t(c)];
          cmb += w;
          if (!aev.empty()) evsum += w * aev[size_t(a) * kNumCombos + size_t(c)];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
        if (have_values) v.action_ev_avg.push_back(cmb > 0 ? evsum / cmb : 0);
      }
    }
  }

  McStubOptions opts_;
  std::unique_ptr<McTree> tree_;
  uint64_t memory_ = 0;
  bool deterministic_ = false;
  std::string spot_json_;
  int32_t threads_ = 12;
  uint32_t iteration_ = 0, values_iteration_ = 0;
};

}  // namespace

EngineInfo mccfr_stub_engine_info() {
  EngineInfo e;
  e.id = "nlhe_mccfr";
  e.name = "NLHE MCCFR (2-10 seats)";
  e.version = "0.0.0-stub";
  e.caps.exact_values = false;
  e.caps.exploitability = false;
  e.caps.node_locking = true;  // as the real nlhe_mccfr (MC18); the stub's own capabilities() report false
  e.caps.tree_editing = false;
  e.caps.resumable = true;
  e.caps.isomorphism = true;  // 169 preflop classes, lossless
  e.caps.runouts = false;
  e.caps.multiway = true;
  e.caps.preflop = true;
  e.caps.max_seats = 10;
  // nlhe_mccfr (MC6): Full (resumable) and Standard; MC6 adds SaveMode::kPreflopOnly (mccfr.md §7). The stub's
  // own capabilities() report none.
  e.caps.save_modes = (1u << uint32_t(SaveMode::kFull)) | (1u << uint32_t(SaveMode::kStandard));
  e.caps.card_abstraction = false;  // true once a blueprint has an abstracted postflop (MC10)
  e.caps.sampled = true;
  e.metrics.push_back({"avg_pos_regret_mbb", "Average positive regret", "mbb/hand", true});
  e.metrics.push_back({"samples", "Traversals", "", false});
  e.metrics.push_back({"pruned_pct", "Pruned actions", "%", true});
  e.metrics.push_back({"nashconv_mbb", "NashConv (exact games only)", "mbb/hand", true});
  // MC18 (the real registry's list): with locks, on exact games (2-3 seats), each seat's best-response gain.
  for (int s = 0; s < 3; ++s)
    e.metrics.push_back({"gain_pct_seat" + std::to_string(s), "Best-response gain seat " + std::to_string(s), "% pot", true});
  for (int s = 0; s < 10; ++s)
    e.metrics.push_back({"ev_seat" + std::to_string(s), "EV seat " + std::to_string(s) + " (estimate)", "mbb/hand", false});
  e.primary_metric = "avg_pos_regret_mbb";
  e.options_schema_json = kOptionsSchema;
  return e;
}

std::unique_ptr<session::SolveBackend> make_mccfr_stub_backend(McStubOptions opts) {
  return std::make_unique<McStubBackend>(opts);
}

}  // namespace gs::api::stub
