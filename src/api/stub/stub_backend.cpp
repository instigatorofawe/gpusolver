#include "api/stub/stub_backend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <thread>

#include "api/stub/stub_game.hpp"
#include "spot/spot_key.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"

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
uint64_t board_hash(const std::vector<int>& b) {
  uint64_t h = 7;
  for (int c : b) h = mix64(h ^ uint64_t(c + 1));
  return h;
}

class StubBackend final : public session::SolveBackend {
 public:
  explicit StubBackend(StubBackendOptions o) : opts_(o) {}

  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    set_phase("tree");
    game_ = std::make_unique<StubGame>(parse_stub_spot(req.spot_json.empty() ? default_stub_spot_json()
                                                                               : req.spot_json));
    iso_ = req.options.engine_json.find("\"isomorphism\":false") == std::string::npos;
    counts_ = stub_counts(*game_, iso_);
    char buf[200];
    std::snprintf(buf, sizeof buf, "Building tree... %lld flop / %lld turn / %lld river decisions; %lld river boards",
                  (long long)counts_.decisions[1], (long long)counts_.decisions[2], (long long)counts_.decisions[3],
                  (long long)counts_.boards[3]);
    log(buf);
    set_phase("allocating");
    if (req.options.engine_json.find("\"_test_fail_oom\":true") != std::string::npos) throw std::bad_alloc();
    backend_ = req.options.engine_json.find("\"backend\":\"cpu\"") != std::string::npos ? "cpu" : "hybrid";
    spot_json_ = req.spot_json.empty() ? default_stub_spot_json() : req.spot_json;
    // U5: Job::build_from_file sets "_resume_file" in engine_json; restore the saved iteration from its header.
    const size_t rk = req.options.engine_json.find("\"_resume_file\":\"");
    if (rk != std::string::npos) {
      size_t p = rk + 16;
      std::string rfile;
      while (p < req.options.engine_json.size() && req.options.engine_json[p] != '"') {
        if (req.options.engine_json[p] == '\\' && p + 1 < req.options.engine_json.size()) ++p;
        rfile.push_back(req.options.engine_json[p++]);
      }
      std::ifstream in(rfile, std::ios::binary);
      char magic[6]{};
      uint32_t ver = 0;
      uint64_t hlen = 0;
      if (in.read(magic, 6) && in.read(reinterpret_cast<char*>(&ver), 4) &&
          in.read(reinterpret_cast<char*>(&hlen), 8) && hlen < (16ull << 20)) {
        std::string hdr(size_t(hlen), '\0');
        if (in.read(hdr.data(), std::streamsize(hlen))) {
          const size_t ik = hdr.find("\"iterations\":");
          if (ik != std::string::npos) {
            const long it = std::strtol(hdr.c_str() + ik + 13, nullptr, 10);
            if (it > 0) {
              iteration_ = uint32_t(it);
              values_iteration_ = uint32_t(it);
            }
          }
        }
      }
      log("Restored stub solver state at iteration " + std::to_string(iteration_));
    }
  }
  std::string backend_name() const override { return backend_ + " (stub)"; }
  uint64_t memory_bytes() const override { return counts_.bytes; }
  Capabilities capabilities() const override {
    Capabilities c;
    c.resumable = has_full_state_;
    c.save_modes = 1u << uint32_t(SaveMode::kStandard);
    if (has_full_state_) c.save_modes |= 1u << uint32_t(SaveMode::kFull);
    return c;
  }
  std::string spot_json() const override { return spot_json_; }
  std::string provenance_json() const override {
    return R"({"engine":"hu_postflop","version":"stub","backend":")" + backend_ + R"(","iterations":)" +
           std::to_string(iteration_) + "}";
  }

  void set_performance(Performance, int32_t threads) override { threads_ = threads > 0 ? threads : 12; }
  int32_t threads() const override { return threads_; }
  bool needs_warmup() const override { return opts_.needs_warmup; }
  void iterate(uint32_t n) override {
    if (opts_.ms_per_iteration > 0)
      std::this_thread::sleep_for(std::chrono::microseconds(int64_t(opts_.ms_per_iteration * 1000 * n)));
    iteration_ += n;
  }
  uint32_t iteration() const override { return iteration_; }
  MetricVec measure() override {
    // Exploitability (% pot) decaying like a typical DCFR trace: ~1% at 80 iterations.
    const double pct = 25.0 * std::pow(double(iteration_) + 1.0, -0.75);
    const double pot = double(game_->spot().pot);
    const double ev0 = pot * 0.42, ev1 = pot - ev0;
    return {{"exploitability_pct", pct, iteration_},
            {"exploitability_chips", pct / 100.0 * pot, iteration_},
            {"ev_seat0", ev0, iteration_},
            {"ev_seat1", ev1, iteration_},
            {"mes_seat0", ev0 + pct / 100.0 * pot, iteration_},
            {"mes_seat1", ev1 + pct / 100.0 * pot, iteration_}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }

  void value_pass() override { values_iteration_ = iteration_; }
  uint32_t values_iteration() const override { return values_iteration_; }

  PathResolution resolve(const std::string& path) override {
    PathResolution r;
    auto w = game_->walk(path, r.status);
    if (!w) return r;
    r.display_path = game_->canonical(*w);
    r.resolved_path = game_->resolved(*w);
    return r;
  }

  LineResult line(const std::string& path) override {
    LineResult r;
    auto w = game_->walk(path, r.status);
    if (!w) return r;
    const Served sv = served(*w);
    r.nodes.reserve(w->states.size());
    for (size_t i = 0; i < w->states.size(); ++i) r.nodes.push_back(display_header(*w, sv, i));
    return r;
  }

  NodeView node(const NodeQuery& q) override {
    NodeView v;
    auto w = game_->walk(q.path, v.status);
    if (!w) return v;
    const Served sv = served(*w);
    fill_node(sv.solved, q, v);
    to_display(*w, sv, v);
    return v;
  }

  NavResult navigate(const NodeQuery& q) override {
    NavResult r;
    auto w = game_->walk(q.path, r.status);
    if (!w) return r;
    const Served sv = served(*w);
    if (q.with_line)
      for (size_t i = 0; i < w->states.size(); ++i) r.line.push_back(display_header(*w, sv, i));
    fill_node(sv.solved, q, r.node);
    to_display(*w, sv, r.node);
    return r;
  }

  ChanceView chance(const std::string& path) override {
    ChanceView v;
    auto w = game_->walk(path, v.status);
    if (!w) return v;
    const GameState& s = w->states.back();
    v.path = game_->canonical(*w);
    if (s.kind != NodeKind::kChance) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    v.street = Street(int(s.street) + 1);
    for (int c = 0; c < 52; ++c) {
      CardOutcome o;
      o.card = c;
      if (std::find(s.board.begin(), s.board.end(), c) != s.board.end()) {
        o.state = CardState::kDead;
      } else {
        o.representative = iso_ ? game_->representative(s.board, c) : c;
        o.state = o.representative == c ? CardState::kDealt : CardState::kIsomorphic;
      }
      v.cards.push_back(o);
    }
    return v;
  }

  std::string canonical_path(const std::string& any_form, Status& out) override {
    std::string p = any_form;
    const std::string scheme = "isolver://open?";
    if (p.rfind(scheme, 0) == 0) {  // deep link: take the path= parameter (no percent-decoding in the stub)
      const size_t k = p.find("path=");
      p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
    }
    auto w = game_->walk(p, out);
    return w ? game_->canonical(*w) : std::string();
  }

  SaveResult save(const std::string& file, SaveMode mode, const SaveContext& ctx) override {
    SaveResult r;
    if (mode != SaveMode::kStandard && !(mode == SaveMode::kFull && has_full_state_)) {
      r.status = {Code::kUnsupported, "Full save is unavailable for this solution", ""};
      return r;
    }
    const char* mode_str = mode == SaveMode::kFull ? "full" : "standard";
    // The stub writes a header-only gs.sol/2 file (no sections): enough for probe_solution, Store, recents, and
    // Job::build_from_file resume in stub gate/e2e runs.
    const spot::SpotKeyResult key = spot::spot_key(spot_json_);
    const std::string key_member = key.status.ok() ? R"("spot_key":")" + key.spot_key + R"(",)" : std::string();
    const std::string header = R"({"schema":"gs.sol/2","game":"hu_postflop","seats":2,"save_mode":")" +
                               std::string(mode_str) + R"(","solution_id":")" + ctx.solution_id +
                               R"(",)" + key_member + R"("stub":true,"spot":)" + spot_json_ + R"(,"provenance":)" + provenance_json() +
                               R"(,"sections":[]})";
    std::ofstream f(file, std::ios::binary);
    if (!f) {
      r.status = {Code::kIo, "cannot write " + file, ""};
      return r;
    }
    const char magic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
    f.write(magic, 6);
    const uint32_t version = 2;
    const uint64_t len = header.size();
    f.write(reinterpret_cast<const char*>(&version), 4);
    f.write(reinterpret_cast<const char*>(&len), 8);
    f.write(header.data(), std::streamsize(header.size()));
    if (!f) {
      r.status = {Code::kIo, "write failed: " + file, ""};
      return r;
    }
    r.solution_id = ctx.solution_id;
    r.file = file;
    r.bytes = 18 + header.size();
    return r;
  }

  void set_loaded(uint32_t it, bool full) {
    iteration_ = it;
    values_iteration_ = it;
    has_full_state_ = full;
  }

 private:
  // Suit isomorphism as in the engine (nav/navigator.hpp): a node reached through an isomorphic card is its
  // solved instance (the resolved path) seen in the display suits. Its data come from the solved walk, and
  // display combo c reads the solved combo permute_suit(c, perm); the path, Pio id and board stay the
  // display ones. Without this the stub served an isomorphic card its own pseudo-random strategies and
  // values while reporting it "solved as" its representative.
  struct Served {
    StubGame::Walk solved;
    std::array<uint8_t, 4> perm{0, 1, 2, 3};
    bool permuted = false;
  };
  Served served(const StubGame::Walk& w) const {
    Served sv;
    if (iso_) sv.perm = game_->suit_perm(w);
    sv.permuted = sv.perm != std::array<uint8_t, 4>{0, 1, 2, 3};
    Status st;
    std::optional<StubGame::Walk> solved;
    if (sv.permuted) solved = game_->walk(game_->resolved(w), st);
    sv.permuted = solved.has_value();
    sv.solved = solved ? std::move(*solved) : w;
    return sv;
  }
  NodeHeader display_header(const StubGame::Walk& w, const Served& sv, size_t i) const {
    NodeHeader h = header(sv.solved, i);
    if (!sv.permuted) return h;
    StubGame::Walk sub;
    sub.states.assign(w.states.begin(), w.states.begin() + long(i) + 1);
    sub.steps.assign(w.steps.begin(), w.steps.begin() + long(i));
    h.path = game_->canonical(sub);
    h.pio_id = game_->pio_id(sub);
    h.board.assign(w.states[i].board.begin(), w.states[i].board.end());
    return h;
  }
  template <typename Vec>
  static void permute_rows(Vec& x, const std::array<uint8_t, 4>& perm) {
    if (x.empty() || x.size() % size_t(kNumCombos) != 0) return;
    const Vec solved = x;
    for (size_t row = 0; row < x.size(); row += size_t(kNumCombos))
      for (int c = 0; c < kNumCombos; ++c)
        x[row + size_t(c)] = solved[row + size_t(combo_index(permute_suit(combo_hole(c), perm)))];
  }
  void to_display(const StubGame::Walk& w, const Served& sv, NodeView& v) const {
    if (!sv.permuted) return;
    v.header = display_header(w, sv, w.states.size() - 1);
    for (auto* x : {&v.reach, &v.strategy, &v.ev, &v.equity, &v.eqr, &v.action_ev, &v.matchups})
      permute_rows(*x, sv.perm);
    permute_rows(v.present, sv.perm);
    permute_rows(v.made_category, sv.perm);
    permute_rows(v.draw_flags, sv.perm);
  }

  // Reach of `seat` per combo at state index `upto` of the walk.
  void reach(const StubGame::Walk& w, size_t upto, int seat, float* out) const {
    const auto& weights = game_->spot().weights[seat];
    std::vector<int> board = w.states[upto].board;
    CardMask bm = 0;
    for (int c : board) bm |= card_bit(Card(c));
    for (int c = 0; c < kNumCombos; ++c) out[c] = overlaps(combo_mask(c), bm) ? 0.f : weights[c];
    std::string prefix = "-";
    float strat[16];
    for (size_t i = 0; i < upto; ++i) {
      const GameState& s = w.states[i];
      const Step& st = w.steps[i];
      if (s.kind == NodeKind::kDecision && s.actor == seat) {
        const auto acts = game_->actions(s);
        int ai = 0;
        while (ai < int(acts.size()) && acts[ai].token != st.token) ++ai;
        for (int c = 0; c < kNumCombos; ++c) {
          if (out[c] == 0.f) continue;
          game_->strategy(prefix, int(acts.size()), iteration_, c, strat);
          out[c] *= strat[ai];
        }
      }
      prefix = prefix == "-" ? st.token : prefix + "/" + st.token;
    }
  }

  NodeHeader header(const StubGame::Walk& w, size_t i) const {
    const GameState& s = w.states[i];
    StubGame::Walk sub;
    sub.states.assign(w.states.begin(), w.states.begin() + long(i) + 1);
    sub.steps.assign(w.steps.begin(), w.steps.begin() + long(i));
    NodeHeader h;
    h.path = game_->canonical(sub);
    h.pio_id = game_->pio_id(sub);
    h.kind = s.kind;
    h.street = s.street;
    h.actor = s.kind == NodeKind::kDecision ? s.actor : -1;
    h.board.assign(s.board.begin(), s.board.end());
    h.pot = game_->pot(s);
    for (int p = 0; p < 2; ++p) {
      h.stacks.push_back(game_->spot().stack - s.total_commit[p]);
      h.committed.push_back(game_->spot().pot / 2 + s.total_commit[p]);
    }
    if (s.kind == NodeKind::kDecision) {
      const auto acts = game_->actions(s);
      h.actions.assign(acts.begin(), acts.end());
      std::vector<float> r(kNumCombos);
      reach(w, i, s.actor, r.data());
      std::vector<double> f(acts.size(), 0.0);
      double tot = 0;
      float strat[16];
      for (int c = 0; c < kNumCombos; ++c) {
        if (r[c] == 0.f) continue;
        game_->strategy(h.path, int(acts.size()), iteration_, c, strat);
        for (size_t a = 0; a < acts.size(); ++a) f[a] += double(r[c]) * strat[a];
        tot += r[c];
      }
      for (double& x : f) x = tot > 0 ? x / tot : 0;
      h.action_freq = std::move(f);
      if (i + 1 < w.states.size())
        for (size_t a = 0; a < acts.size(); ++a)
          if (acts[a].token == w.steps[i].token) h.taken = int32_t(a);
    } else if (s.kind == NodeKind::kChance && i + 1 < w.states.size()) {
      h.taken = 0;
    }
    return h;
  }

  void fill_node(const StubGame::Walk& w, const NodeQuery& q, NodeView& v) const {
    const size_t last = w.states.size() - 1;
    const GameState& s = w.states[last];
    v.header = header(w, last);
    v.seats = {{0, game_->spot().seat_ids[0], "OOP"}, {1, game_->spot().seat_ids[1], "IP"}};
    v.resolved_path = game_->resolved(w);
    v.iteration = iteration_;
    v.values_iteration = values_iteration_;
    v.values_stale = values_iteration_ < iteration_;
    if (q.fields & kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);  // E6
    const int A = int(v.header.actions.size());
    std::vector<float> rch(2 * kNumCombos);
    for (int p = 0; p < 2; ++p) reach(w, last, p, rch.data() + p * kNumCombos);
    CardMask bm = 0;
    for (int c : s.board) bm |= card_bit(Card(c));
    v.present.resize(2 * kNumCombos);
    for (int p = 0; p < 2; ++p)
      for (int c = 0; c < kNumCombos; ++c)
        v.present[p * kNumCombos + c] = game_->spot().weights[p][c] > 0 && !overlaps(combo_mask(c), bm);
    if (q.fields & kReach) v.reach = rch;
    std::vector<float> strat;
    if (A > 0) {
      strat.assign(size_t(A) * kNumCombos, 0.f);
      float tmp[16];
      for (int c = 0; c < kNumCombos; ++c) {
        if (!v.present[s.actor * kNumCombos + c]) continue;
        game_->strategy(v.header.path, A, iteration_, c, tmp);
        for (int a = 0; a < A; ++a) strat[size_t(a) * kNumCombos + c] = tmp[a];
      }
      if (q.fields & kStrategy) v.strategy = strat;
    }
    const bool have_values = values_iteration_ > 0;
    const double pot = double(v.header.pot);
    const uint64_t bh = board_hash(s.board);
    std::vector<float> eq(2 * kNumCombos), ev(2 * kNumCombos);
    for (int p = 0; p < 2; ++p)
      for (int c = 0; c < kNumCombos; ++c) {
        if (!v.present[p * kNumCombos + c]) continue;
        const double e = 0.15 + 0.7 * unit(mix64(bh ^ uint64_t(c) * 31 ^ uint64_t(p)));
        eq[p * kNumCombos + c] = float(e);
        ev[p * kNumCombos + c] = float(pot * e * (0.85 + 0.3 * unit(mix64(bh ^ uint64_t(c) * 17 ^ 99))));
      }
    if (have_values && (q.fields & kValues)) v.ev = ev;
    if (have_values && (q.fields & kEquity)) v.equity = eq;
    if (have_values && !v.values_stale && (q.fields & kValues) && (q.fields & kEquity)) {
      v.eqr.resize(2 * kNumCombos);
      for (size_t i = 0; i < v.eqr.size(); ++i)
        v.eqr[i] = eq[i] > 0 && pot > 0 ? float(ev[i] / (double(eq[i]) * pot)) : 0.f;
    }
    std::vector<float> aev;
    if (A > 0 && have_values) {
      aev.assign(size_t(A) * kNumCombos, 0.f);
      for (int a = 0; a < A; ++a)
        for (int c = 0; c < kNumCombos; ++c)
          if (v.present[s.actor * kNumCombos + c])
            aev[size_t(a) * kNumCombos + c] =
                float(ev[s.actor * kNumCombos + c] * (0.9 + 0.2 * unit(mix64(uint64_t(a) * 131 ^ uint64_t(c)))));
      if (q.fields & kActionValues) v.action_ev = aev;
    }
    // Range-level aggregates (always filled; cheap), weighted as nodeview.md §5: values by
    // wgt[s][c] = reach[s][c] x matchups[s][c] (opponent reach compatible with c), action_freq by reach alone.
    std::vector<double> wgt(2 * kNumCombos, 0.0);
    const bool want_m = (q.fields & kMatchups) != 0;
    if (want_m) v.matchups.assign(2 * kNumCombos, 0.f);
    for (int p = 0; p < 2; ++p) {
      const float* opp = rch.data() + (1 - p) * kNumCombos;
      double total = 0;
      std::array<double, 52> per_card{};
      for (int d = 0; d < kNumCombos; ++d) {
        if (!v.present[(1 - p) * kNumCombos + d]) continue;
        const Hole h = combo_hole(d);
        total += opp[d];
        per_card[h.c1] += opp[d];
        per_card[h.c2] += opp[d];
      }
      for (int c = 0; c < kNumCombos; ++c) {
        if (!v.present[p * kNumCombos + c]) continue;
        const Hole h = combo_hole(c);
        const double opp_same = v.present[(1 - p) * kNumCombos + c] ? opp[c] : 0.0;
        const double m = std::max(0.0, total - per_card[h.c1] - per_card[h.c2] + opp_same);
        wgt[size_t(p) * kNumCombos + c] = double(rch[p * kNumCombos + c]) * m;
        if (want_m) v.matchups[size_t(p) * kNumCombos + c] = float(m);
      }
    }
    for (int p = 0; p < 2; ++p) {
      double combos = 0, wsum = 0, evs = 0, eqs = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(p) * kNumCombos + c;
        combos += rch[i];
        wsum += wgt[i];
        evs += wgt[i] * ev[i];
        eqs += wgt[i] * eq[i];
      }
      v.seat_combos.push_back(combos);
      if (have_values) {
        v.seat_ev.push_back(wsum > 0 ? evs / wsum : 0);
        v.seat_equity.push_back(wsum > 0 ? eqs / wsum : 0);
        if (!v.values_stale) v.seat_eqr.push_back(wsum > 0 && eqs > 0 && pot > 0 ? evs / (eqs * pot) : 0);
      }
    }
    if (A > 0) {
      const double tot = v.seat_combos[s.actor];
      double wtot = 0;
      for (int c = 0; c < kNumCombos; ++c) wtot += wgt[size_t(s.actor) * kNumCombos + c];
      for (int a = 0; a < A; ++a) {
        double cmb = 0, wcmb = 0, evsum = 0;
        for (int c = 0; c < kNumCombos; ++c) {
          const double st = strat[size_t(a) * kNumCombos + c];
          cmb += double(rch[s.actor * kNumCombos + c]) * st;
          const double wa = wgt[size_t(s.actor) * kNumCombos + c] * st;
          wcmb += wa;
          if (!aev.empty()) evsum += wa * aev[size_t(a) * kNumCombos + c];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
        v.action_freq_real.push_back(wtot > 0 ? wcmb / wtot : 0);
        if (have_values) v.action_ev_avg.push_back(wcmb > 0 ? evsum / wcmb : 0);
      }
    }
  }

  StubBackendOptions opts_;
  std::unique_ptr<StubGame> game_;
  StubCounts counts_;
  bool iso_ = true;
  bool has_full_state_ = true;
  std::string backend_ = "hybrid", spot_json_;
  int32_t threads_ = 12;
  uint32_t iteration_ = 0, values_iteration_ = 0;
};

}  // namespace

std::unique_ptr<session::SolveBackend> make_stub_backend(StubBackendOptions opts) {
  return std::make_unique<StubBackend>(opts);
}

std::unique_ptr<session::SolveBackend> make_loaded_stub_backend(const std::string& spot_json, uint32_t iteration,
                                                                bool full) {
  auto b = std::make_unique<StubBackend>(StubBackendOptions{0, false});
  BuildRequest req;
  req.spot_json = spot_json;
  b->build(req, [](const std::string&) {}, [](const std::string&) {});
  b->set_performance(Performance::kBalanced, 0);
  b->set_loaded(iteration, full);
  return b;
}

const std::string& default_stub_spot_json() {
  static const std::string s =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"rake":{"pct":0,"cap":0},"chip_unit":1},)"
      R"("seats":[{"id":"BB","stack":975,)"
      R"("range":"99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s"},)"
      R"({"id":"BTN","stack":975,"range":"22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"}],)"
      R"("start":{"street":"flop","board":"QsJh2h","pot":55},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"flop":[{"seat":"BB","bet":"33"},{"seat":"BTN","bet":"33"}],)"
      R"("turn":[{"seat":"BB","bet":"75","raise":"3x"},{"seat":"BTN","bet":"75","raise":"3x"}],)"
      R"("river":[{"seat":"BB","bet":"75","raise":"3x"},{"seat":"BTN","bet":"75","raise":"3x"}]},)"
      R"("add_allin_spr":1.5,"force_allin_spr":0.15,"merging":0.1}})";
  return s;
}

}  // namespace gs::api::stub
