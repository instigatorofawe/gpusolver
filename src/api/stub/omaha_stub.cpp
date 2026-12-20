#include "api/stub/omaha_stub.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/variant.hpp"
#include "nav/navigator.hpp"
#include "spot/spot.hpp"

namespace gs::api::stub {

namespace {

uint64_t mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

double unit(uint64_t h) { return double(h >> 11) * (1.0 / 9007199254740992.0); }

uint64_t hash_board(const std::vector<Card>& b) {
  uint64_t h = 0x123456789ABCDEF0ull;
  for (Card c : b) h = mix64(h ^ (uint64_t(c) + 1));
  return h;
}

class OmahaStubBackend final : public session::SolveBackend {
 public:
  explicit OmahaStubBackend(OmahaStubOptions opts) : opts_(opts) {}

  void build(const session::BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    set_phase("tree");
    if (req.options.engine_json.find("\"blueprint\":true") != std::string::npos) opts_.blueprint = true;
    // PL7e-3 (tests): node views at the root only, hand tables everywhere, as a PLO4 blueprint's postflop.
    if (req.options.engine_json.find("\"root_node_views_only\":true") != std::string::npos)
      opts_.root_node_views_only = true;
    const spot::CheckResult r = spot::check(req.spot_json);
    if (const Diagnostic* e = r.first_error())
      throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
    if (!r.hu) throw std::invalid_argument("/game: expected a heads-up postflop spot");
    spot_ = *r.hu;
    if (spot_.variant == Variant::kNlhe)
      throw std::invalid_argument("/game/variant: hu_postflop_omaha_stub serves Omaha spots (plo4/plo5/plo6)");
    spot_json_ = r.normalized_json;
    spot_key_ = r.spot_key;
    tree_ = std::make_unique<ActionTree>(spot_.tree);

    set_phase("allocating");
    hands_ = spot::omaha_hand_sets(spot_);
    for (int s = 0; s < 2; ++s) {
      uint64_t h = 1469598103934665603ull ^ uint64_t(hands_[size_t(s)].k);
      for (HandIndex id : hands_[size_t(s)].ids) h = (h ^ id) * 1099511628211ull;
      hands_key_[size_t(s)] = h ? h : 1;
    }

    nav::SpotMeta meta;
    for (int s = 0; s < 2; ++s) {
      meta.seats[size_t(s)].id = spot_.seat_id[size_t(s)];
      meta.seats[size_t(s)].role = s == 0 ? "OOP" : "IP";
      meta.seats[size_t(s)].stack = tree_->config().effective_stack;
      meta.seats[size_t(s)].start_committed = spot_.start_committed[size_t(s)] / spot_.chip_unit;
    }
    nav_ = std::make_unique<nav::Navigator>(*tree_, spot_.board, std::array<std::vector<Hole>, 2>{},
                                            std::array<std::vector<float>, 2>{}, false, std::move(meta));
    iteration_ = 0;
    values_it_ = 1;
    cache_.clear();
    log("Built hu_postflop_omaha_stub (" + std::string(variant_name(spot_.variant)) + ", " +
        std::to_string(hands_[0].size()) + " / " + std::to_string(hands_[1].size()) + " hands)");
  }

  std::string backend_name() const override { return opts_.blueprint ? "cpu (stub blueprint)" : "cpu (stub)"; }
  uint64_t memory_bytes() const override { return uint64_t(hands_[0].size() + hands_[1].size()) * 32ull; }

  Capabilities capabilities() const override {
    Capabilities c;
    c.exact_values = !opts_.blueprint;
    c.exploitability = !opts_.blueprint;
    c.node_locking = false;
    c.tree_editing = false;
    c.resumable = false;
    c.isomorphism = false;
    c.runouts = false;
    c.multiway = false;
    c.preflop = false;
    c.max_seats = 2;
    c.save_modes = 1u << uint32_t(SaveMode::kStandard);
    c.card_abstraction = opts_.blueprint;
    c.sampled = opts_.blueprint;
    c.variants = {std::string(variant_name(spot_.variant))};
    c.limits = {std::string(limit_name(spot_.tree.limit))};
    c.hand_tables = true;
    return c;
  }

  std::string spot_json() const override { return spot_json_; }
  std::string provenance_json() const override {
    return "{\"engine\":\"hu_postflop_omaha_stub\",\"version\":\"stub\",\"backend\":\"cpu (stub)\",\"iterations\":" +
           std::to_string(iteration_) + "}";
  }

  void set_performance(Performance, int32_t threads) override { threads_ = threads > 0 ? threads : 4; }
  int32_t threads() const override { return threads_; }

  void iterate(uint32_t n) override {
    if (opts_.ms_per_iter > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(n * opts_.ms_per_iter, 20)));
    iteration_ += n;
  }
  uint32_t iteration() const override { return iteration_; }

  MetricVec measure() override {
    const double pot = tree_ ? double(tree_->config().starting_pot) : 100.0;
    const double pct = std::max(0.05, 5.0 / (1.0 + 0.1 * double(iteration_)));
    return {{"exploitability_pct", pct, iteration_},
            {"exploitability_chips", pot * pct * 0.01, iteration_},
            {"ev_seat0", pot * 0.48, iteration_},
            {"ev_seat1", pot * 0.52, iteration_}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }

  void value_pass() override { values_it_ = std::max<uint32_t>(1, iteration_); }
  uint32_t values_iteration() const override { return values_it_; }

  session::PathResolution resolve(const std::string& path) override {
    const nav::Navigator::Resolution r = nav_->resolve(path);
    return {r.status, r.display_path, r.resolved_path, r.suit_perm};
  }

  std::string canonical_path(const std::string& any_form, Status& out) override {
    return nav_->canonical_path(any_form, out);
  }

  LineResult line(const std::string& path) override {
    LineResult r = nav_->line(path);
    if (!r.status.ok()) return r;
    Status st;
    if (const auto w = nav_->walk(path, st)) fill_line_freqs(*w, r.nodes);
    return r;
  }

  NodeView node(const NodeQuery& q) override {
    if (opts_.root_node_views_only && !(q.path.empty() || q.path == "-")) {
      NodeView u;
      u.status = {Code::kUnsupported, "node views are served at the root only (stub option)", q.path};
      return u;
    }
    NodeView v = nav_->node(q, iteration_);
    if (!v.status.ok()) return v;
    Status st;
    const auto w = nav_->walk(q.path, st);
    if (!w) {
      v.status = st;
      return v;
    }
    fill_node_summary(*w, q, v);
    return v;
  }

  NavResult navigate(const NodeQuery& q) override {
    NavResult r;
    r.node = node(q);
    r.status = r.node.status;
    if (r.status.ok() && q.with_line) {
      const LineResult l = line(q.path);
      if (l.status.ok()) r.line = l.nodes;
    }
    return r;
  }

  ChanceView chance(const std::string& path) override { return nav_->chance(path); }

  // One seat at one node: the synthetic arrays a HandQueryView points into (PL7e: two at once for within_at).
  struct StubView {
    std::vector<Card> board;
    std::array<std::vector<float>, 2> reach;
    std::vector<float> matchups, equity, ev, strategy, action_ev;
    std::vector<int32_t> buckets;
    HandQueryView v;
  };

  // Fills `d` for `path` and `seat` (-1: the node's actor, resolved into `seat`); a failed status otherwise.
  Status make_view(const std::string& path, int& seat, StubView& d) {
    Status st;
    const auto w = nav_->walk(path, st);
    if (!w) return st;
    const uint32_t node_id = w->nodes.back();
    const TreeNode& tn = tree_->node(node_id);
    if (seat < 0) {
      if (tn.kind != gs::NodeKind::kDecision)
        return {Code::kInvalidArgument, "no seat acts at this node: name a seat (0 or 1)", "seat"};
      seat = tn.player;
    }

    d.board = walk_board(*w);
    const std::vector<Card>& board = d.board;
    const CardMask bm = board_mask(board);
    const uint64_t bh = hash_board(board);
    const uint64_t node_seed = mix64(uint64_t(node_id) * 0x9E3779B97F4A7C15ull ^ bh);
    const HandSet& hs = hands_[size_t(seat)];
    const size_t n = size_t(hs.size());

    d.reach = compute_reach(*w, board);
    const auto& reach = d.reach;
    const int opp = 1 - seat;
    double opp_tot = 0.0;
    for (float r : reach[size_t(opp)]) opp_tot += double(r);

    // Deterministic synthetic matchups, equity, EV, action_ev, strategy, and (optional) buckets.
    std::vector<float>& matchups = d.matchups;
    std::vector<float>& equity = d.equity;
    std::vector<float>& ev = d.ev;
    matchups.assign(n, 0.0f);
    equity.assign(n, 0.0f);
    ev.assign(n, 0.0f);
    const double pot = double(tree_->pot(node_id));
    for (size_t i = 0; i < n; ++i) {
      if ((hs.masks[i] & bm) || !(reach[size_t(seat)][i] > 0.0f)) continue;
      const uint64_t h = mix64(node_seed ^ uint64_t(hs.ids[i]) ^ (uint64_t(seat) << 40));
      const double blk = 0.04 + 0.14 * unit(mix64(h ^ 1));  // 4%-18% opponent range blocked
      matchups[i] = float(opp_tot * (1.0 - blk));
      const double eq = 0.05 + 0.90 * unit(mix64(h ^ 2));
      equity[i] = float(eq);
      ev[i] = float((eq - 0.15 + 0.30 * unit(mix64(h ^ 3))) * pot);
    }

    StringVec actions;
    std::vector<float>& strategy = d.strategy;
    std::vector<float>& action_ev = d.action_ev;
    if (tn.kind == gs::NodeKind::kDecision && seat == tn.player) {
      const size_t na = size_t(tn.num_children);
      actions.reserve(na);
      for (int a = 0; a < tn.num_children; ++a) actions.push_back(to_string(tree_->action(node_id, a)));
      strategy.assign(na * n, 0.0f);
      action_ev.assign(na * n, 0.0f);
      for (size_t i = 0; i < n; ++i) {
        if ((hs.masks[i] & bm) || !(reach[size_t(seat)][i] > 0.0f)) continue;
        const uint64_t base_h =
            opts_.blueprint ? mix64(node_seed ^ uint64_t((hs.ids[i] + bh) % 64))
                            : mix64(node_seed ^ uint64_t(hs.ids[i]));
        double sum = 0.0;
        std::array<double, 16> p{};
        const size_t m = std::min(na, p.size());
        for (size_t a = 0; a < m; ++a) {
          p[a] = 0.05 + unit(mix64(base_h ^ (a + 10)));
          sum += p[a];
        }
        for (size_t a = 0; a < na; ++a) {
          const double prob = a < m ? p[a] / sum : 0.0;
          strategy[a * n + i] = float(prob);
          action_ev[a * n + i] = ev[i] + float((unit(mix64(base_h ^ (a + 100))) - 0.5) * 0.2 * pot);
        }
      }
    }

    std::vector<int32_t>& buckets = d.buckets;
    if (opts_.blueprint) {
      buckets.assign(n, -1);
      for (size_t i = 0; i < n; ++i)
        if (!(hs.masks[i] & bm)) buckets[i] = int32_t((hs.ids[i] + bh) % 64);
    }

    HandQueryView& v = d.v;
    v.variant = spot_.variant;
    v.board = d.board;
    v.hands = &hs;
    v.hands_key = hands_key_[size_t(seat)];
    v.reach = reach[size_t(seat)];
    v.matchups = matchups;
    v.opp_total_reach = opp_tot;
    v.actions = std::move(actions);
    v.strategy = strategy;
    v.ev = ev;
    v.equity = equity;
    v.action_ev = action_ev;
    v.pot = pot;
    v.buckets = buckets;
    v.values_key = mix64(node_seed ^ uint64_t(seat) ^ (uint64_t(values_it_) << 16));
    return {};
  }

  HandTablePage query_hands(const HandTableQuery& q) override {
    HandTablePage page;
    auto fail_page = [&](Code c, std::string msg, std::string loc) {
      page.status = {c, std::move(msg), std::move(loc)};
      return page;
    };
    if (!nav_ || !tree_) return fail_page(Code::kStale, "no solution", "");
    if (q.seat < -1 || q.seat > 1)
      return fail_page(Code::kInvalidArgument, "seat must be -1 (the actor), 0 or 1", "seat");
    int seat = q.seat;
    StubView at;
    if (Status st = make_view(q.path, seat, at); !st.ok()) {
      page.status = std::move(st);
      return page;
    }
    if (!q.within_at.empty()) {  // PL7e: the group is selected at another node
      if (opts_.blueprint)  // as the real blueprint (variant_backend)
        return fail_page(Code::kUnsupported, "this engine does not evaluate a group at another node", "within_at");
      StubView wv;
      if (Status st = make_view(q.within_at, seat, wv); !st.ok()) {
        st.location = "within_at";
        page.status = std::move(st);
        return page;
      }
      page = gs::query_hands(at.v, wv.v, q, cache_);
    } else {
      page = gs::query_hands(at.v, q, cache_);
    }
    if (page.status.ok()) page.values_iteration = std::max<uint32_t>(1, values_it_);
    return page;
  }

  SaveResult save(const std::string& file, SaveMode mode, const session::SaveContext& ctx) override {
    SaveResult r;
    if (mode != SaveMode::kStandard) {
      r.status = {Code::kUnsupported, "stub supports Standard save only", ""};
      return r;
    }
    const std::string hdr = "{\"schema\":\"gs.sol/2\",\"game\":\"hu_postflop_omaha\",\"stub\":true,\"solution_id\":\"" +
                            ctx.solution_id + "\",\"save_mode\":\"standard\",\"iterations\":" +
                            std::to_string(iteration_) + ",\"spot\":" + spot_json_ +
                            ",\"provenance\":" + provenance_json() + ",\"sections\":[]}";
    std::ofstream out(file, std::ios::binary);
    if (!out) {
      r.status = {Code::kIo, "cannot write " + file, ""};
      return r;
    }
    const char magic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
    const uint32_t ver = 2;
    const uint64_t len = hdr.size();
    out.write(magic, 6);
    out.write(reinterpret_cast<const char*>(&ver), 4);
    out.write(reinterpret_cast<const char*>(&len), 8);
    out.write(hdr.data(), std::streamsize(hdr.size()));
    r.solution_id = ctx.solution_id;
    r.bytes = 18 + hdr.size();
    return r;
  }

 private:
  static CardMask board_mask(const std::vector<Card>& b) {
    CardMask m = 0;
    for (Card c : b) m |= card_bit(c);
    return m;
  }

  std::vector<Card> walk_board(const nav::Walk& w) const {
    std::vector<Card> b = spot_.board;
    for (const auto& s : w.steps)
      if (s.deal) b.push_back(s.display);
    return b;
  }

  std::array<std::vector<float>, 2> compute_reach(const nav::Walk& w, const std::vector<Card>& board) const {
    std::array<std::vector<float>, 2> reach;
    const CardMask bm = board_mask(board);
    for (int s = 0; s < 2; ++s) {
      reach[size_t(s)] = hands_[size_t(s)].weights;
      const auto& masks = hands_[size_t(s)].masks;
      for (size_t i = 0; i < masks.size(); ++i)
        if (masks[i] & bm) reach[size_t(s)][i] = 0.0f;
    }
    std::vector<Card> cur_b = spot_.board;
    for (size_t step = 0; step + 1 < w.size(); ++step) {
      if (w.steps[step].deal) {
        cur_b.push_back(w.steps[step].display);
        continue;
      }
      const uint32_t nid = w.nodes[step];
      const TreeNode& tn = tree_->node(nid);
      if (tn.kind != gs::NodeKind::kDecision) continue;
      const int p = tn.player;
      const size_t na = size_t(tn.num_children);
      const size_t a_taken = size_t(w.steps[step].action);
      const uint64_t bh = hash_board(cur_b);
      const uint64_t seed = mix64(uint64_t(nid) * 0x9E3779B97F4A7C15ull ^ bh);
      const HandSet& hs = hands_[size_t(p)];
      auto& r = reach[size_t(p)];
      for (size_t i = 0; i < r.size(); ++i) {
        if (!(r[i] > 0.0f)) continue;
        const uint64_t h = opts_.blueprint ? mix64(seed ^ uint64_t((hs.ids[i] + bh) % 64))
                                           : mix64(seed ^ uint64_t(hs.ids[i]));
        double sum = 0.0, pa = 0.0;
        for (size_t a = 0; a < na; ++a) {
          const double v = 0.05 + unit(mix64(h ^ (a + 10)));
          sum += v;
          if (a == a_taken) pa = v;
        }
        r[i] *= float(sum > 0 ? pa / sum : 0.0);
      }
    }
    return reach;
  }

  void fill_line_freqs(const nav::Walk& w, NodeHeaderVec& line) const {
    for (size_t i = 0; i < line.size() && i < w.size(); ++i) {
      const TreeNode& tn = tree_->node(w.nodes[i]);
      if (tn.kind != gs::NodeKind::kDecision) continue;
      const size_t na = size_t(tn.num_children);
      line[i].action_freq.assign(na, na > 0 ? 1.0 / double(na) : 0.0);
    }
  }

  void fill_node_summary(const nav::Walk& w, const NodeQuery& q, NodeView& v) const {
    const uint32_t nid = w.nodes.back();
    const TreeNode& tn = tree_->node(nid);
    const std::vector<Card> board = walk_board(w);
    const auto reach = compute_reach(w, board);
    v.live_seats = {0, 1};
    v.flags.abstracted = opts_.blueprint;
    v.flags.locks = false;
    // PL7e (pl7e.md §3): the navigator's flag (a dealt card or a street still to come); the solution's
    // capabilities bound it (the blueprint's runouts are off).
    if (opts_.blueprint) v.flags.runouts = false;
    v.values_estimated = opts_.blueprint;
    v.values_iteration = std::max<uint32_t>(1, values_it_);
    v.values_stale = false;
    v.seat_combos.clear();
    for (int s = 0; s < 2; ++s) {
      double tot = 0.0;
      for (float r : reach[size_t(s)]) tot += double(r);
      v.seat_combos.push_back(tot);
    }
    const double pot = double(tree_->pot(nid));
    if (q.fields & kValues) v.seat_ev = {pot * 0.48, pot * 0.52};
    if (q.fields & kEquity) v.seat_equity = {0.49, 0.51};
    if ((q.fields & kValues) && (q.fields & kEquity)) v.seat_eqr = {0.98, 1.02};
    if (tn.kind == gs::NodeKind::kDecision && (q.fields & kStrategy)) {
      const int p = tn.player;
      const size_t na = size_t(tn.num_children);
      const uint64_t bh = hash_board(board);
      const uint64_t seed = mix64(uint64_t(nid) * 0x9E3779B97F4A7C15ull ^ bh);
      const HandSet& hs = hands_[size_t(p)];
      const auto& r = reach[size_t(p)];
      std::vector<double> cmb(na, 0.0);
      double tot = 0.0;
      for (size_t i = 0; i < r.size(); ++i) {
        if (!(r[i] > 0.0f)) continue;
        tot += double(r[i]);
        const uint64_t h = opts_.blueprint ? mix64(seed ^ uint64_t((hs.ids[i] + bh) % 64))
                                           : mix64(seed ^ uint64_t(hs.ids[i]));
        double sum = 0.0;
        std::array<double, 16> pr{};
        const size_t m = std::min(na, pr.size());
        for (size_t a = 0; a < m; ++a) sum += pr[a] = 0.05 + unit(mix64(h ^ (a + 10)));
        for (size_t a = 0; a < m; ++a) cmb[a] += double(r[i]) * (pr[a] / sum);
      }
      v.action_combos = cmb;
      v.action_freq.resize(na, 0.0);
      v.action_ev_avg.resize(na, pot * 0.48);
      for (size_t a = 0; a < na; ++a) v.action_freq[a] = tot > 0 ? cmb[a] / tot : 0.0;
      v.header.action_freq = v.action_freq;
    }
  }

  OmahaStubOptions opts_;
  spot::HuSpot spot_;
  std::string spot_json_, spot_key_;
  std::unique_ptr<ActionTree> tree_;
  std::array<HandSet, 2> hands_;
  std::array<uint64_t, 2> hands_key_{0, 0};
  std::unique_ptr<nav::Navigator> nav_;
  HandQueryCache cache_;
  uint32_t iteration_ = 0;
  uint32_t values_it_ = 1;
  int32_t threads_ = 4;
};

}  // namespace

std::unique_ptr<session::SolveBackend> make_omaha_stub_backend(OmahaStubOptions opts) {
  return std::make_unique<OmahaStubBackend>(opts);
}

}  // namespace gs::api::stub
