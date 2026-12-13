// Exact + sampled 3-way blueprint flop evaluation (flop_eval.hpp, mc14.md §7).
//
// Projects a 3-way blueprint flop root into Mw3Solver (when it fits memory), runs DCFR to the requested target,
// lifts the blueprint's 3-way bucketed policy into the exact unabstracted 3-way game via set_average_strategy(),
// and measures exact zero-bias 3-way EVs, per-seat best-response gains, exact NashConv, reach-weighted per-street
// L1 distances, and per-hand-class root EVs (T3) alongside the sampled abstract-game evaluator (bp3_eval.hpp).
#include "api/flop_eval.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/bp3_eval.hpp"
#include "spot/multiway_tree.hpp"
#include "spot/spot.hpp"

namespace gs::api::detail {

using gs::NodeKind;
using gs::Street;
using gs::street_index;

namespace {

using nlohmann::json;
constexpr uint16_t kNoBucket = 0xFFFF;

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string fmt_gb(uint64_t bytes) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f GB", double(bytes) / 1e9);
  return buf;
}

json vec3(const std::array<double, 3>& v) { return json::array({v[0], v[1], v[2]}); }

RakeRule rake_of(const spot::MultiwaySpot& ms) {
  RakeRule rake;
  rake.rate = ms.rake_pct / 100.0;
  rake.cap = ms.rake_cap ? (*ms.rake_cap / ms.chip_unit) : std::numeric_limits<double>::infinity();
  rake.no_flop_no_drop = ms.no_flop_no_drop;
  return rake;
}

// Exact 3-way compatible opponent-pair weight per hand of hero seat `p`, given the other two seats'
// reach vectors (indexed by `hands[seat]`), via 52-card inclusion-exclusion.
void joint_compat_3p(const std::array<const std::vector<Hole>*, 3>& hands, int p, const std::vector<double>& ra,
                     const std::vector<double>& rb, std::vector<double>& out) {
  const int sa_seat = (p + 1) % 3;
  const int sb_seat = (p + 2) % 3;
  const auto& ha = *hands[size_t(sa_seat)];
  const auto& hb = *hands[size_t(sb_seat)];
  const auto& hp = *hands[size_t(p)];

  std::array<double, kNumCombos> wa{};
  std::array<double, kNumCombos> wb{};
  for (size_t i = 0; i < ha.size(); ++i) {
    if (ra[i] > 0.0) wa[size_t(combo_index(ha[i]))] = ra[i];
  }
  for (size_t j = 0; j < hb.size(); ++j) {
    if (rb[j] > 0.0) wb[size_t(combo_index(hb[j]))] = rb[j];
  }

  double sum_a = 0.0, sum_b = 0.0, pab = 0.0;
  std::array<double, kNumCards> ca{}, cb{}, pc{};
  for (int c = 0; c < kNumCombos; ++c) {
    const double a = wa[size_t(c)];
    const double b = wb[size_t(c)];
    if (a == 0.0 && b == 0.0) continue;
    const Hole h = combo_hole(c);
    sum_a += a;
    sum_b += b;
    ca[h.c1] += a;
    ca[h.c2] += a;
    cb[h.c1] += b;
    cb[h.c2] += b;
    const double ab = a * b;
    if (ab > 0.0) {
      pab += ab;
      pc[h.c1] += ab;
      pc[h.c2] += ab;
    }
  }

  out.resize(hp.size());
  for (size_t i = 0; i < hp.size(); ++i) {
    const Hole h = hp[i];
    const int ci = combo_index(h);
    const double ah = wa[size_t(ci)];
    const double bh = wb[size_t(ci)];
    const double ta = sum_a - ca[h.c1] - ca[h.c2] + ah;
    const double tb = sum_b - cb[h.c1] - cb[h.c2] + bh;
    const double d_ab = pab - pc[h.c1] - pc[h.c2] + ah * bh;
    double o_ab = 0.0;
    for (int z = 0; z < kNumCards; ++z) {
      if (z == h.c1 || z == h.c2 || ca[size_t(z)] == 0.0 || cb[size_t(z)] == 0.0) continue;
      const int x1 = combo_index(Card(z), h.c1);
      const int x2 = combo_index(Card(z), h.c2);
      const double fa = ca[size_t(z)] - wa[size_t(x1)] - wa[size_t(x2)];
      const double fb = cb[size_t(z)] - wb[size_t(x1)] - wb[size_t(x2)];
      o_ab += fa * fb;
    }
    out[i] = std::max(0.0, ta * tb - (o_ab - d_ab));
  }
}

// Lazy per-(street, board) bucket cache for lifting a 3-way AbstractRootPolicy onto Mw3Solver.
class Lift3 {
 public:
  Lift3(const session::AbstractRootPolicy& pol, const mw3::Mw3Solver& solver) : pol_(pol), s_(solver) {
    for (int p = 0; p < 3; ++p) {
      combo_[size_t(p)].resize(size_t(s_.num_hands(p)));
      for (int i = 0; i < s_.num_hands(p); ++i) combo_[size_t(p)][size_t(i)] = combo_index(s_.hands(p)[size_t(i)]);
    }
  }

  const std::vector<uint16_t>& buckets(Street st, int b) {
    auto& cache = cache_[size_t(street_index(st))];
    if (cache.size() <= size_t(b)) cache.resize(size_t(s_.layout().num_boards(st)));
    std::vector<uint16_t>& v = cache[size_t(b)];
    if (v.empty()) {
      const mw3::Mw3BoardInstance& bi = s_.layout().board(st, b);
      v.assign(size_t(kNumCombos), kNoBucket);
      pol_.board_buckets(std::span<const Card>(bi.cards.data(), bi.num_cards), v);
    }
    return v;
  }

  // Action-major (k x num_hands(p)) strategy for template node `tn` on board `b` of street `st`.
  void strategy(uint32_t tn, Street st, int b, int p, std::vector<float>& out) {
    const int k = int(pol_.num_actions(tn));
    const int nh = s_.num_hands(p);
    out.assign(size_t(k) * size_t(nh), 0.f);
    const std::vector<uint16_t>& bk = buckets(st, b);
    for (int i = 0; i < nh; ++i) {
      const uint16_t bu = bk[size_t(combo_[size_t(p)][size_t(i)])];
      if (bu == kNoBucket) {
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = 1.f / float(k);
        continue;
      }
      const float* row = pol_.row(tn, bu);
      for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = row[a];
    }
  }

 private:
  const session::AbstractRootPolicy& pol_;
  const mw3::Mw3Solver& s_;
  std::array<std::vector<int>, 3> combo_;
  std::array<std::vector<std::vector<uint16_t>>, 3> cache_;
};

struct L1 {
  std::array<double, 3> num{}, den{};
};

// Walks every (node, board) instance of MultiwayTree x Mw3Layout: accumulates reach-weighted L1 distance
// between the exact solve and lifted blueprint strategy, then overwrites the solver's average strategy
// with the lifted blueprint strategy.
class T1Walk3 {
 public:
  T1Walk3(mw3::Mw3Solver& solver, Lift3& lift) : s_(solver), lift_(lift), t_(solver.tree()) {
    for (int p = 0; p < 3; ++p) hand_ptrs_[size_t(p)] = &s_.hands(p);
  }

  void run(L1& out) {
    std::array<std::vector<double>, 3> r;
    for (int p = 0; p < 3; ++p) r[size_t(p)].assign(s_.initial_weights(p).begin(), s_.initial_weights(p).end());
    visit(0, 0, r, 1.0, out);
  }

 private:
  void visit(uint32_t n, int b, const std::array<std::vector<double>, 3>& r, double prob, L1& out) {
    const spot::MwNode& nd = t_.node(n);
    if (nd.kind == NodeKind::kFold || nd.kind == NodeKind::kShowdown) return;
    if (nd.kind == NodeKind::kChance) {
      const auto [first, last] = s_.layout().child_boards(nd.street, b);
      const ChanceOutcomes& oc = s_.layout().outcomes(nd.street, b);
      const Street next = Street(street_index(nd.street) + 1);
      std::vector<int> mult(oc.dealt.size(), 1);
      for (const IsoChild& ic : oc.iso) ++mult[ic.rep];
      const uint32_t child = t_.children(n)[0];
      for (int j = first; j < last; ++j) {
        const mw3::Mw3BoardInstance& bi = s_.layout().board(next, j);
        const CardMask dealt = card_bit(bi.cards[size_t(bi.num_cards) - 1]);
        std::array<std::vector<double>, 3> rc = r;
        for (int p = 0; p < 3; ++p) {
          for (size_t i = 0; i < rc[size_t(p)].size(); ++i) {
            if (s_.hands(p)[i].mask() & dealt) rc[size_t(p)][i] = 0.0;
          }
        }
        visit(child, j, rc, prob * double(mult[size_t(j - first)]) / double(oc.num_children()), out);
      }
      return;
    }
    const int p = int(nd.player);
    const int k = int(nd.num_children);
    const int nh = s_.num_hands(p);
    std::vector<float> ex(size_t(k) * size_t(nh)), bp;
    s_.average_strategy(n, b, ex.data());
    lift_.strategy(n, nd.street, b, p, bp);

    std::vector<double> opp_compat;
    joint_compat_3p(hand_ptrs_, p, r[size_t((p + 1) % 3)], r[size_t((p + 2) % 3)], opp_compat);
    const size_t si = size_t(street_index(nd.street));
    for (int i = 0; i < nh; ++i) {
      const double w = r[size_t(p)][size_t(i)] * opp_compat[size_t(i)] * prob;
      if (!(w > 0.0)) continue;
      double d = 0.0;
      for (int a = 0; a < k; ++a) {
        d += std::abs(double(bp[size_t(a) * size_t(nh) + size_t(i)]) - double(ex[size_t(a) * size_t(nh) + size_t(i)]));
      }
      out.num[si] += w * d;
      out.den[si] += w;
    }

    s_.set_average_strategy(n, b, bp.data());
    const auto kids = t_.children(n);
    for (int a = 0; a < k; ++a) {
      std::array<std::vector<double>, 3> rc = r;
      for (int i = 0; i < nh; ++i) rc[size_t(p)][size_t(i)] *= double(ex[size_t(a) * size_t(nh) + size_t(i)]);
      visit(kids[size_t(a)], b, rc, prob, out);
    }
  }

  mw3::Mw3Solver& s_;
  Lift3& lift_;
  const spot::MultiwayTree& t_;
  std::array<const std::vector<Hole>*, 3> hand_ptrs_{};
};

// Checks that the bucket map is invariant under every suit swap Mw3Layout's 3-player isomorphism uses.
std::string iso_bucket_mismatch_3p(const session::AbstractRootPolicy& pol, const spot::MultiwaySpot& ms,
                                   const std::array<std::vector<Hole>, 3>& holes,
                                   const std::array<std::vector<float>, 3>& weights) {
  const int rbs = int(ms.board.size());
  if (rbs >= 5) return {};
  std::vector<int> combos;
  {
    std::vector<char> in(size_t(kNumCombos), 0);
    for (int p = 0; p < 3; ++p)
      for (const Hole& h : holes[size_t(p)]) in[size_t(combo_index(h))] = 1;
    for (int c = 0; c < kNumCombos; ++c)
      if (in[size_t(c)]) combos.push_back(c);
  }
  std::vector<uint16_t> vr(static_cast<size_t>(kNumCombos)), vc(static_cast<size_t>(kNumCombos));
  auto same = [&](const std::vector<Card>& rep, const std::vector<Card>& child, int a, int b) {
    pol.board_buckets(std::span<const Card>(rep.data(), rep.size()), vr);
    pol.board_buckets(std::span<const Card>(child.data(), child.size()), vc);
    auto sw = [&](Card card) {
      const int su = suit_of(card);
      return make_card(rank_of(card), su == a ? b : su == b ? a : su);
    };
    for (int c : combos) {
      if (vr[size_t(c)] == kNoBucket) continue;
      const Hole h = combo_hole(c);
      if (vc[size_t(combo_index(sw(h.c1), sw(h.c2)))] != vr[size_t(c)]) return false;
    }
    return true;
  };
  auto text = [](const std::vector<Card>& bd) {
    std::string str;
    for (Card c : bd) str += card_string(c);
    return str;
  };
  auto plus = [](std::vector<Card> bd, Card c) {
    bd.push_back(c);
    return bd;
  };
  const ChanceOutcomes oc = mw3::next_card_outcomes_3p(ms.board, holes, weights, true, rbs);
  for (const IsoChild& ic : oc.iso) {
    const Card rep_c = oc.dealt[ic.rep];
    const int a = suit_of(rep_c), b = suit_of(ic.card);
    const std::vector<Card> rb = plus(ms.board, rep_c), cb = plus(ms.board, ic.card);
    if (!same(rb, cb, a, b)) return text(cb) + " against " + text(rb);
    if (rbs + 1 >= 5) continue;
    const CardMask used = mask_of(rb);
    for (int x = 0; x < 52; ++x) {
      if (used & card_bit(Card(x))) continue;
      const int sx = suit_of(Card(x));
      const Card y = make_card(rank_of(Card(x)), sx == a ? b : sx == b ? a : sx);
      if (!same(plus(rb, Card(x)), plus(cb, y), a, b)) return text(plus(cb, y)) + " against " + text(plus(rb, Card(x)));
    }
  }
  if (rbs + 1 < 5) {
    for (const Card t_card : oc.dealt) {
      const std::vector<Card> tb = plus(ms.board, t_card);
      const ChanceOutcomes o2 = mw3::next_card_outcomes_3p(tb, holes, weights, true, rbs);
      for (const IsoChild& ic : o2.iso) {
        const Card rep_c = o2.dealt[ic.rep];
        const std::vector<Card> rb = plus(tb, rep_c), cb = plus(tb, ic.card);
        if (!same(rb, cb, suit_of(rep_c), suit_of(ic.card))) return text(cb) + " against " + text(rb);
      }
    }
  }
  return {};
}

json sampled_to_json(const mccfr::nlhe::SampledEval3Result& sr) {
  return {
      {"deals", sr.deals},
      {"seed", sr.seed},
      {"nash_conv_chips", sr.nash_conv},
      {"nash_conv_pct", sr.nash_conv_pct},
      {"mean_gain_pct", sr.mean_gain_pct},
      {"value", vec3(sr.value)},
      {"br", vec3(sr.best_response)},
      {"gain_chips", vec3(sr.gain)},
      {"gain_pct", vec3(sr.gain_pct)},
      {"seconds", sr.seconds},
  };
}

}  // namespace

FlopEval evaluate_flop_mw3(const Projection& proj, const session::AbstractRootPolicy& pol, const FlopEvalQuery& q,
                           const mccfr::nlhe::SampledEval3Result* precomputed_sampled,
                           uint64_t available_memory_override) {
  using clock = std::chrono::steady_clock;
  FlopEval out;
  const auto t_all = clock::now();

  const spot::MultiwaySpot ms = spot::compile_multiway(proj.spot_json);
  const spot::MultiwayTree tree(ms.tree);
  mccfr::nlhe::check_mw3_policy_parity(tree, pol);

  const CardMask bm = mask_of(ms.board);
  std::array<PrivateHands, 3> hands;
  std::array<std::vector<Hole>, 3> holes;
  std::array<std::vector<float>, 3> weights;
  for (int p = 0; p < 3; ++p) {
    hands[size_t(p)] = private_hands(ms.ranges[size_t(p)], bm);
    if (hands[size_t(p)].hands.empty()) {
      throw std::invalid_argument("evaluate_flop_mw3: seat " + std::to_string(p) + " has no hands left on board");
    }
    holes[size_t(p)] = hands[size_t(p)].hands;
    weights[size_t(p)] = hands[size_t(p)].weights;
  }

  auto t0 = clock::now();
  std::string iso_mismatch;
  if (q.isomorphism) iso_mismatch = iso_bucket_mismatch_3p(pol, ms, holes, weights);
  const double iso_check_s = q.isomorphism ? seconds_since(t0) : 0.0;
  const bool use_iso = q.isomorphism && iso_mismatch.empty();

  // Memory preflight & automatic c16 selection (or sampled-only fallback if even c16 exceeds RAM).
  const mw3::Mw3MemoryEstimate est = mw3::estimate_mw3_memory(tree, ms.board, holes, weights, {use_iso, false});
  const uint64_t nh_sum = uint64_t(holes[0].size() + holes[1].size() + holes[2].size());
  const uint64_t rank_bytes = uint64_t(std::max<int64_t>(1, est.boards[2])) * nh_sum * 4u;
  const uint64_t f32_bytes = uint64_t(est.total_bytes_f32) + rank_bytes;
  const uint64_t c16_bytes = uint64_t(est.total_bytes_c16) + rank_bytes;
  const uint64_t avail =
      available_memory_override > 0 ? available_memory_override : platform::available_memory_bytes();

  const double pot = double(tree.config().starting_pot);  // engine chips
  const double bb = ms.bb / ms.chip_unit;                 // engine chips per big blind
  auto pct = [&](double chips) { return 100.0 * chips / pot; };
  auto mbb = [&](double chips) { return 1000.0 * chips / bb; };

  json rep;
  rep["schema"] = "gs.flop_eval/1";
  rep["units"] = {
      {"chips", "the projected spot's chip units"},
      {"pct", "percent of the projected spot's starting pot"},
      {"mbb", "thousandths of a big blind"},
      {"bb", "big blinds"},
      {"values", "chips relative to the root pot (won - postflop_commit - rake; 3 seats sum to pot - rake)"},
      {"l1", "sum over actions of |blueprint - exact| (0 to 2), weighted by the 3-way compatible reach of "
             "(hand, node) under the exact profile"}};
  rep["source"] = json::parse(proj.derived_from_json.empty() ? "{}" : proj.derived_from_json);

  if (c16_bytes > avail) {
    const mccfr::nlhe::SampledEval3Result sampled =
        precomputed_sampled ? *precomputed_sampled : mccfr::nlhe::evaluate_sampled_flop3(ms, pol, {16384, 1});
    rep["projection"] = {{"players", 3},
                         {"spot_key", proj.spot_key},
                         {"root_path", proj.root_path},
                         {"seats", proj.seat_ids},
                         {"pot", proj.pot},
                         {"stack", proj.stack},
                         {"combos", proj.combos},
                         {"hands", {holes[0].size(), holes[1].size(), holes[2].size()}},
                         {"nodes", tree.size()},
                         {"isomorphism", use_iso},
                         {"isomorphism_requested", q.isomorphism},
                         {"buckets_suit_invariant", q.isomorphism ? json(iso_mismatch.empty()) : json(nullptr)},
                         {"iso_check_s", iso_check_s},
                         {"compressed_16bit", true},
                         {"abstraction", pol.fingerprint},
                         {"buckets", {pol.buckets[0], pol.buckets[1], pol.buckets[2]}},
                         {"memory_bytes", c16_bytes}};
    if (!iso_mismatch.empty()) {
      rep["projection"]["isomorphism_note"] =
          "off: the bucket map is not invariant under the suit swaps isomorphism uses (" + iso_mismatch + ")";
    }
    rep["exact"] = nullptr;
    rep["t1"] = nullptr;
    rep["t2"] = nullptr;
    rep["t2_note"] = "richer best responder (T2) is heads-up only";
    rep["t3"] = nullptr;
    rep["exact_skipped_reason"] =
        "exact 3-way solver needs " + fmt_gb(c16_bytes) + " (c16), exceeding available " + fmt_gb(avail);
    rep["sampled"] = sampled_to_json(sampled);
    rep["peak_memory_bytes"] = 0;
    rep["seconds"] = seconds_since(t_all);
    out.report_json = rep.dump();
    out.exact_exploitability_pct = 0.0;
    out.blueprint_exploitability_pct = sampled.mean_gain_pct;
    return out;
  }

  mw3::Mw3SolverOptions so;
  so.use_isomorphism = use_iso;
  so.compressed_16bit = f32_bytes > avail;
  so.rake = rake_of(ms);
  so.num_threads = q.threads;

  t0 = clock::now();
  mw3::Mw3Solver solver(tree, ms.board, std::move(hands), so);
  const double build_s = seconds_since(t0);
  const uint64_t exact_bytes = uint64_t(solver.memory_bytes());

  // ---- Exact 3-way solve
  t0 = clock::now();
  json trace = json::array();
  mw3::Mw3EvalResult ex_eval = solver.evaluate();
  trace.push_back({0, seconds_since(t0), ex_eval.mean_gain_pct});
  const uint32_t max_it = std::max<uint32_t>(1, q.max_iterations);
  while (solver.iterations() < max_it && ex_eval.mean_gain_pct > q.target_pct) {
    const uint32_t step =
        std::min<uint32_t>(max_it - solver.iterations(), std::clamp<uint32_t>(solver.iterations() / 4, 5, 50));
    solver.iterate(int(step));
    ex_eval = solver.evaluate();
    trace.push_back({solver.iterations(), seconds_since(t0), ex_eval.mean_gain_pct});
  }
  const double solve_s = seconds_since(t0);
  const mw3::Mw3RootValues ex_rv = solver.root_values();

  // ---- T1: exact zero-bias lift, L1 distance, exact 3-way best response & NashConv
  t0 = clock::now();
  Lift3 lift(pol, solver);
  T1Walk3 walk(solver, lift);
  L1 l1;
  walk.run(l1);
  const mw3::Mw3EvalResult bp_eval = solver.evaluate();
  const mw3::Mw3RootValues bp_rv = solver.root_values();
  const double t1_s = seconds_since(t0);

  // ---- T3: per-hand-class root EV comparison for all 3 seats
  std::array<const std::vector<Hole>*, 3> hand_ptrs{&solver.hands(0), &solver.hands(1), &solver.hands(2)};
  std::array<std::vector<double>, 3> init_w;
  for (int p = 0; p < 3; ++p) init_w[size_t(p)].assign(solver.initial_weights(p).begin(), solver.initial_weights(p).end());
  json t3 = json::array();
  for (int p = 0; p < 3; ++p) {
    const auto& hp = solver.hands(p);
    const auto& wp = solver.initial_weights(p);
    std::vector<double> opp_compat;
    joint_compat_3p(hand_ptrs, p, init_w[size_t((p + 1) % 3)], init_w[size_t((p + 2) % 3)], opp_compat);
    std::vector<double> w(169), ee(169), eb(169), combos(169);
    for (size_t i = 0; i < hp.size(); ++i) {
      const double nw = double(wp[i]) * opp_compat[i];
      const int cls = hand_class_of_combo(combo_index(hp[i]));
      w[size_t(cls)] += nw;
      combos[size_t(cls)] += double(wp[i]);
      ee[size_t(cls)] += nw * double(ex_rv.ev[size_t(p)][i]);
      eb[size_t(cls)] += nw * double(bp_rv.ev[size_t(p)][i]);
    }
    double wsum = 0.0, bias = 0.0, abs_bias = 0.0, worst = 0.0;
    std::string worst_cls;
    json classes = json::array();
    for (int cls = 0; cls < 169; ++cls) {
      if (!(w[size_t(cls)] > 0.0)) continue;
      const double ev_ex = ee[size_t(cls)] / w[size_t(cls)];
      const double ev_bp = eb[size_t(cls)] / w[size_t(cls)];
      const double diff = (ev_bp - ev_ex) / bb;
      classes.push_back({{"class", hand_class_name(cls)},
                         {"combos", combos[size_t(cls)]},
                         {"ev_exact_bb", ev_ex / bb},
                         {"ev_blueprint_bb", ev_bp / bb},
                         {"diff_bb", diff}});
      wsum += w[size_t(cls)];
      bias += w[size_t(cls)] * diff;
      abs_bias += w[size_t(cls)] * std::abs(diff);
      if (std::abs(diff) > std::abs(worst)) {
        worst = diff;
        worst_cls = hand_class_name(cls);
      }
    }
    t3.push_back({{"seat", proj.seat_ids.size() > size_t(p) ? proj.seat_ids[size_t(p)] : std::string()},
                  {"mean_diff_bb", wsum > 0.0 ? bias / wsum : 0.0},
                  {"mean_abs_diff_bb", wsum > 0.0 ? abs_bias / wsum : 0.0},
                  {"max_abs_diff_bb", std::abs(worst)},
                  {"max_class", worst_cls},
                  {"classes", classes}});
  }

  // ---- Sampled abstract-game companion measurement
  const mccfr::nlhe::SampledEval3Result sampled =
      precomputed_sampled ? *precomputed_sampled : mccfr::nlhe::evaluate_sampled_flop3(ms, pol, {4096, 1});

  rep["projection"] = {{"players", 3},
                       {"spot_key", proj.spot_key},
                       {"root_path", proj.root_path},
                       {"seats", proj.seat_ids},
                       {"pot", proj.pot},
                       {"stack", proj.stack},
                       {"combos", proj.combos},
                       {"hands", {solver.num_hands(0), solver.num_hands(1), solver.num_hands(2)}},
                       {"nodes", tree.size()},
                       {"isomorphism", use_iso},
                       {"isomorphism_requested", q.isomorphism},
                       {"buckets_suit_invariant", q.isomorphism ? json(iso_mismatch.empty()) : json(nullptr)},
                       {"iso_check_s", iso_check_s},
                       {"compressed_16bit", solver.compressed_16bit()},
                       {"abstraction", pol.fingerprint},
                       {"buckets", {pol.buckets[0], pol.buckets[1], pol.buckets[2]}},
                       {"memory_bytes", exact_bytes}};
  if (!iso_mismatch.empty()) {
    rep["projection"]["isomorphism_note"] =
        "off: the bucket map is not invariant under the suit swaps isomorphism uses (" + iso_mismatch + ")";
  }

  const double ex_mean_chips = ex_eval.nash_conv / 3.0;
  rep["exact"] = {{"iterations", solver.iterations()},
                  {"target_pct", q.target_pct},
                  {"exploitability_chips", ex_mean_chips},
                  {"exploitability_pct", ex_eval.mean_gain_pct},
                  {"exploitability_mbb", mbb(ex_mean_chips)},
                  {"nash_conv_chips", ex_eval.nash_conv},
                  {"nash_conv_pct", ex_eval.nash_conv_pct},
                  {"nash_conv_mbb", mbb(ex_eval.nash_conv)},
                  {"br", vec3(ex_eval.best_response_values)},
                  {"value", vec3(ex_eval.current_values)},
                  {"game_value", vec3(ex_rv.game_value)},
                  {"trace", trace},
                  {"build_s", build_s},
                  {"solve_s", solve_s}};

  const double bp_mean_chips = bp_eval.nash_conv / 3.0;
  json t1;
  t1["exploitability_chips"] = bp_mean_chips;
  t1["exploitability_pct"] = bp_eval.mean_gain_pct;
  t1["exploitability_mbb"] = mbb(bp_mean_chips);
  t1["nash_conv_chips"] = bp_eval.nash_conv;
  t1["nash_conv_pct"] = bp_eval.nash_conv_pct;
  t1["nash_conv_mbb"] = mbb(bp_eval.nash_conv);
  t1["br"] = vec3(bp_eval.best_response_values);
  t1["value"] = vec3(bp_eval.current_values);
  t1["game_value"] = vec3(bp_rv.game_value);
  json gain = json::array(), gain_pct = json::array(), vs = json::array(), vdiff = json::array();
  for (int p = 0; p < 3; ++p) {
    gain.push_back(bp_eval.gains[size_t(p)]);
    gain_pct.push_back(pct(bp_eval.gains[size_t(p)]));
    vs.push_back(pct(bp_eval.best_response_values[size_t(p)] - ex_eval.current_values[size_t(p)]));
    vdiff.push_back(bp_eval.current_values[size_t(p)] - ex_eval.current_values[size_t(p)]);
  }
  t1["gain_chips"] = gain;
  t1["gain_pct"] = gain_pct;
  t1["br_vs_exact_pct"] = vs;
  t1["value_diff_chips"] = vdiff;
  json l1j = json::object();
  double num = 0.0, den = 0.0;
  const char* street_names[3] = {"flop", "turn", "river"};
  for (int st = 0; st < 3; ++st) {
    if (l1.den[size_t(st)] > 0.0) l1j[street_names[st]] = l1.num[size_t(st)] / l1.den[size_t(st)];
    num += l1.num[size_t(st)];
    den += l1.den[size_t(st)];
  }
  l1j["all"] = den > 0.0 ? num / den : 0.0;
  t1["l1"] = l1j;
  t1["seconds"] = t1_s;
  rep["t1"] = t1;

  rep["t2"] = nullptr;
  rep["t2_note"] = "richer best responder (T2) is heads-up only";
  rep["t3"] = {{"seats", t3},
               {"preflop_shift", nullptr},
               {"note", "per-class root EVs across all 3 seats; preflop re-solve is not included"}};
  rep["sampled"] = sampled_to_json(sampled);
  rep["peak_memory_bytes"] = exact_bytes;
  rep["seconds"] = seconds_since(t_all);

  out.report_json = rep.dump();
  out.exact_exploitability_pct = ex_eval.mean_gain_pct;
  out.blueprint_exploitability_pct = bp_eval.mean_gain_pct;
  return out;
}

}  // namespace gs::api::detail
