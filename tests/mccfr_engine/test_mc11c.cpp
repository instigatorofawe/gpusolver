// MC11c step 1 (docs/design/mc11c.md): the restricted flop set of the game, the exact flop-set evaluator (values, the
// perfect-recall best response against a brute force over every deal, the abstract best response's pure strategy
// and its monotone sweeps, zero NashConv at a full-width CFR solution of a perfect-recall flop-set game, thread
// determinism), the convergence distances (zero against themselves, symmetric, class values consistent with the
// game value, basis weights with the flop set's card removal) and the harness's snapshot schedule (seed pairs
// matched by schedule point). Synthetic buckets, the committed heads-up class table.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/converge.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace cv = gs::mccfr::nlhe::converge;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

std::array<gs::Card, 3> cards3(const char* s) {
  const auto v = gs::parse_cards(s);
  return {(*v)[0], (*v)[1], (*v)[2]};
}

// A small heads-up blueprint: the HU example's preflop rules at `stack` chips, one bet size a street, raise cap 1.
std::string small_spot(int64_t stack) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
  json s = json::parse(f)["spot"];
  for (json& seat : s["seats"]) seat["stack"] = stack;
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = "50";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s.dump();
}

// The game of a spot with a flop set, synthetic buckets and optional per-seat combo lists (weight 1 each).
struct Game {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::unique_ptr<nlhe::PreflopGame> game;
  Game(const std::string& spot, std::vector<nlhe::GameSettings::Flop> flops, std::array<uint32_t, 3> buckets,
       const std::array<std::vector<const char*>, 2>& ranges = {}, bool postflop = true) {
    const gs::spot::CheckResult cr = gs::spot::check_preflop(spot);
    if (const auto* e = cr.first_error()) throw std::runtime_error(e->message);
    normalized = cr.normalized_json;
    rules::CompileResult c = rules::compile_json(normalized);
    if (!c.ok) throw std::runtime_error("compile");
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    nlhe::GameSettings g;
    if (postflop) {
      g.blueprint = std::make_shared<const nlhe::Blueprint>(*tree, normalized);
      g.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic(buckets));
    }
    g.flops = std::move(flops);
    if (!ranges[0].empty()) {
      g.weights.resize(2);
      for (int s = 0; s < 2; ++s) {
        g.weights[size_t(s)].fill(0.f);
        for (const char* h : ranges[size_t(s)]) {
          const auto cs = gs::parse_cards(h);
          g.weights[size_t(s)][size_t(gs::combo_index((*cs)[0], (*cs)[1]))] = 1.f;
        }
      }
    }
    game = std::make_unique<nlhe::PreflopGame>(*tree, g);
  }
};

// A deterministic, non-trivial profile: every preflop row and postflop row a fixed function of (node, class).
std::vector<double> mixed_profile(const rules::PreflopTree& t, uint32_t salt) {
  std::vector<double> p(size_t(169) * size_t(t.counts().actions));
  for (int32_t id : t.decision_nodes()) {
    const rules::Node& nd = t.node(id);
    for (int c = 0; c < 169; ++c) {
      double* row = p.data() + size_t(169) * size_t(t.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
      double s = 0;
      for (int a = 0; a < nd.num_edges; ++a) {
        row[a] = 1.0 + double((uint32_t(id) * 131u + uint32_t(c) * 31u + uint32_t(a) * 7u + salt) % 11u);
        s += row[a];
      }
      for (int a = 0; a < nd.num_edges; ++a) row[a] /= s;
    }
  }
  return p;
}
class MixedPost final : public nlhe::PostflopPolicy {
 public:
  explicit MixedPost(const nlhe::PreflopGame& g, uint32_t salt) : g_(g), salt_(salt) {}
  void row(uint32_t node, uint32_t b, double* out) const override {
    const uint32_t k = g_.tree().node(node).num_children;
    double s = 0;
    for (uint32_t a = 0; a < k; ++a) {
      out[a] = 1.0 + double((node * 17u + b * 13u + a * 5u + salt_) % 7u);
      s += out[a];
    }
    for (uint32_t a = 0; a < k; ++a) out[a] /= s;
  }

 private:
  const nlhe::PreflopGame& g_;
  uint32_t salt_;
};

// The brute force: every deal of a weighted-range flop-set game enumerated (mccfr::evaluate_exact). With
// `perfect_recall` a postflop infoset is the actor's (class, flop bucket, .., this street's bucket), numbered densely
// per street, so evaluate_exact's best response (per node and class) is the perfect-recall best response; else the
// class is the street's bucket (the game's own infoset). evaluate_exact copies the deals, so each deal carries its
// index (in the bucket slots of a third seat, unused heads-up) for the class lookup.
struct Brute {
  using Deal = nlhe::Deal;
  const nlhe::PreflopGame& g;
  bool pr;
  gs::mccfr::PublicTree pub;
  std::vector<Deal> deals;
  std::vector<double> prob;
  std::array<std::map<std::array<uint32_t, 4>, uint32_t>, 3> ids;
  std::array<std::vector<uint32_t>, 3> bucket_of_id;
  std::vector<std::array<std::array<uint32_t, 3>, 2>> key;  // per deal, seat, street: the dense id

  Brute(const nlhe::PreflopGame& game, bool perfect_recall) : g(game), pr(perfect_recall), pub(game.tree()) {
    const auto& s = g.settings();
    const auto f = s.flops.at(0).cards;
    const gs::CardMask fm = gs::card_bit(f[0]) | gs::card_bit(f[1]) | gs::card_bit(f[2]);
    double z = 0;
    std::vector<std::pair<int, int>> pairs;
    for (int a = 0; a < gs::kNumCombos; ++a)
      for (int b = 0; b < gs::kNumCombos; ++b) {
        const double w = double(s.weights[0][size_t(a)]) * double(s.weights[1][size_t(b)]);
        if (w <= 0 || (gs::combo_mask(a) & gs::combo_mask(b)) || ((gs::combo_mask(a) | gs::combo_mask(b)) & fm))
          continue;
        pairs.emplace_back(a, b);
        z += w;
      }
    for (auto [a, b] : pairs) {
      const gs::CardMask used = fm | gs::combo_mask(a) | gs::combo_mask(b);
      for (int t = 0; t < 52; ++t) {
        if ((used >> t) & 1) continue;
        for (int r = 0; r < 52; ++r) {
          if (r == t || ((used >> r) & 1)) continue;
          Deal d{};
          d.hole[0] = gs::combo_hole(a);
          d.hole[1] = gs::combo_hole(b);
          d.cls[0] = uint8_t(gs::hand_class_of_combo(a));
          d.cls[1] = uint8_t(gs::hand_class_of_combo(b));
          d.board = {f[0], f[1], f[2], gs::Card(t), gs::Card(r)};
          deals.push_back(d);
          prob.push_back(double(s.weights[0][size_t(a)]) * double(s.weights[1][size_t(b)]) / z / (45.0 * 44.0));
        }
      }
    }
    if (!g.has_postflop()) return;
    key.resize(deals.size());
    for (size_t i = 0; i < deals.size(); ++i)
      for (int seat = 0; seat < 2; ++seat) {
        std::array<uint32_t, 4> seq{deals[i].cls[size_t(seat)], 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        for (int st = 0; st < 3; ++st) {
          const uint32_t b = g.bucket_of(deals[i], seat, st);
          seq[size_t(st) + 1] = b;
          const std::array<uint32_t, 4> k = pr ? seq : std::array<uint32_t, 4>{0, b, 0, 0};
          auto [it, fresh] = ids[size_t(st)].emplace(k, uint32_t(ids[size_t(st)].size()));
          if (fresh) bucket_of_id[size_t(st)].push_back(b);
          key[i][size_t(seat)][size_t(st)] = it->second;
        }
      }
    for (uint32_t n = g.preflop_nodes(); n < pub.size(); ++n)
      if (pub.nodes[n].kind == gs::mccfr::NodeKind::kDecision)
        pub.nodes[n].num_classes = uint32_t(ids[size_t(g.street_slot(n))].size());
  }
  int num_players() const { return 2; }
  const gs::mccfr::PublicTree& tree() const { return pub; }
  void deal(gs::mccfr::RngStream&, Deal&) const {}
  uint32_t infoset_class(uint32_t node, Deal& d) const {
    if (node < g.preflop_nodes()) return g.infoset_class(node, d);
    const size_t i = size_t(d.bucket[2][0]) | (size_t(d.bucket[2][1]) << 16);
    return key[i][size_t(g.tree().node(node).actor)][size_t(g.street_slot(node))];
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  double utility(uint32_t node, int p, Deal& d) const { return g.utility(node, p, d); }
  template <class F>
  void for_each_deal(F&& f) const {
    for (size_t i = 0; i < deals.size(); ++i) {
      Deal d = deals[i];
      d.bucket[2][0] = uint16_t(i & 0xFFFF);
      d.bucket[2][1] = uint16_t(i >> 16);
      f(d, prob[i]);
    }
  }
  // The policy in this game's classes.
  auto policy(const nlhe::Policy& pol) const {
    return [this, &pol](uint32_t node, uint32_t cls, double* out) {
      const uint32_t k = g.tree().node(node).num_children;
      if (node < g.preflop_nodes()) {
        const rules::Node& rn = g.rules_tree().node(int32_t(node));
        const double* row =
            pol.preflop.data() + size_t(169) * size_t(g.rules_tree().action_offset(rn.decision)) + size_t(cls) * k;
        std::copy(row, row + k, out);
        return;
      }
      pol.postflop->row(node, bucket_of_id[size_t(g.street_slot(node))][cls], out);
    };
  }
};

// The responder plays a pure strategy (the abstract best response's picks), the other seat the base policy.
class PickPost final : public nlhe::PostflopPolicy {
 public:
  PickPost(const nlhe::PreflopGame& g, const nlhe::PostflopPolicy& base, int seat,
           const std::vector<std::vector<uint8_t>>& pick)
      : g_(g), base_(base), seat_(seat), pick_(pick) {}
  void row(uint32_t node, uint32_t b, double* out) const override {
    const auto& nd = g_.tree().node(node);
    if (nd.actor != seat_ || pick_[node].empty()) return base_.row(node, b, out);
    for (uint32_t a = 0; a < nd.num_children; ++a) out[a] = pick_[node][b] == a ? 1.0 : 0.0;
  }

 private:
  const nlhe::PreflopGame& g_;
  const nlhe::PostflopPolicy& base_;
  int seat_;
  const std::vector<std::vector<uint8_t>>& pick_;
};
std::vector<double> with_picks(const rules::PreflopTree& t, std::vector<double> prof, int seat,
                               const std::vector<std::vector<uint8_t>>& pick) {
  for (int32_t id : t.decision_nodes()) {
    const rules::Node& nd = t.node(id);
    if (nd.actor != seat || pick[size_t(id)].empty()) continue;
    for (int c = 0; c < 169; ++c) {
      double* row = prof.data() + size_t(169) * size_t(t.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
      for (int a = 0; a < nd.num_edges; ++a) row[a] = pick[size_t(id)][size_t(c)] == a ? 1.0 : 0.0;
    }
  }
  return prof;
}

const std::array<std::vector<const char*>, 2> kRanges = {std::vector<const char*>{"AhKh", "7c7d", "5s4s"},
                                                         std::vector<const char*>{"QdQc", "AsTd", "9h8h"}};

}  // namespace

// The flop set: deals draw their flop from the set in proportion to the weights, the rest around it; refusals.
TEST(mc11c_flop_set_deals) {
  Game gm(small_spot(500), {{cards3("Kd7h2c"), 1.0}, {cards3("AsQs3d"), 3.0}}, {4, 4, 4});
  const nlhe::PreflopGame& g = *gm.game;
  CHECK(g.restricted_flops());
  gs::mccfr::RngStream rng(7, 0, 0, gs::mccfr::RngPurpose::kTraversal);
  int second = 0;
  const int n = 40000;
  for (int i = 0; i < n; ++i) {
    nlhe::Deal d;
    g.deal(rng, d);
    const bool a = d.board[0] == cards3("Kd7h2c")[0] && d.board[1] == cards3("Kd7h2c")[1];
    const bool b = d.board[0] == cards3("AsQs3d")[0] && d.board[1] == cards3("AsQs3d")[1];
    CHECK(a || b);
    second += b ? 1 : 0;
    gs::CardMask m = 0;
    for (int s = 0; s < 2; ++s) m |= d.hole[size_t(s)].mask();
    for (gs::Card c : d.board) {
      CHECK(!((m >> c) & 1));
      m |= gs::card_bit(c);
    }
    CHECK_EQ(std::popcount(m), 9);
  }
  const double p = double(second) / n, se = std::sqrt(0.75 * 0.25 / n);
  std::printf("  second flop drawn %.4f (want 0.75, se %.4f)\n", p, se);
  CHECK(std::fabs(p - 0.75) < 4 * se);
  // Refusals.
  bool threw = false;
  try {
    Game bad(small_spot(500), {{cards3("Kd7h2c"), 0.0}}, {4, 4, 4});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    Game bad(small_spot(500), {{{gs::Card(0), gs::Card(0), gs::Card(5)}, 1.0}}, {4, 4, 4});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // A card out of range is refused before it is turned into a mask bit (a shift by 64 or more is undefined).
  for (gs::Card bad_card : {gs::Card(52), gs::Card(64), gs::Card(200)}) {
    threw = false;
    try {
      Game bad(small_spot(500), {{{gs::Card(0), gs::Card(5), bad_card}, 1.0}}, {4, 4, 4});
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
}

// The evaluator against the brute force over every deal (weighted ranges, one flop): the profile's values and the
// perfect-recall best response equal evaluate_exact's in the perfect-recall class numbering; the abstract best
// response's pure strategy, played against the profile, is worth exactly its reported value (brute force in the
// game's own classes); abstract <= perfect recall; the sweeps never lose value and start at or above the profile.
TEST(mc11c_flops_eval_matches_brute_force) {
  Game gm(small_spot(500), {{cards3("Kd7h2c"), 1.0}}, {3, 3, 3}, kRanges);
  const nlhe::PreflopGame& g = *gm.game;
  const std::vector<double> prof = mixed_profile(*gm.tree, 3);
  const MixedPost post(g, 5);
  const nlhe::Policy pol{prof, &post};
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator ev(g, &pool);
  nlhe::FlopsEvalOptions o;
  o.ir_sweeps = 3;
  o.keep_ir_strategy = true;
  const nlhe::FlopsEval r = ev.evaluate(pol, o);
  const Brute bpr(g, true);
  std::printf("  brute force: %zu deals, PR classes per street %zu / %zu / %zu\n", bpr.deals.size(), bpr.ids[0].size(),
              bpr.ids[1].size(), bpr.ids[2].size());
  const auto ex = gs::mccfr::evaluate_exact(bpr, bpr.policy(pol));
  for (int s = 0; s < 2; ++s) {
    std::printf("  seat %d: value %.9f (brute %.9f), PR BR %.9f (brute %.9f), IR sweeps", s, r.value[size_t(s)],
                ex.value[size_t(s)], r.br_pr[size_t(s)], ex.best_response[size_t(s)]);
    for (double x : r.br_ir_sweeps[size_t(s)]) std::printf(" %.9f", x);
    std::printf("\n");
    CHECK_NEAR(r.value[size_t(s)], ex.value[size_t(s)], 1e-9);
    CHECK_NEAR(r.br_pr[size_t(s)], ex.best_response[size_t(s)], 1e-9);
    const auto& sw = r.br_ir_sweeps[size_t(s)];
    CHECK_EQ(sw.size(), size_t(3));
    CHECK(sw[0] >= r.value[size_t(s)] - 1e-9);
    for (size_t i = 1; i < sw.size(); ++i) CHECK(sw[i] >= sw[i - 1] - 1e-9);
    CHECK(r.br_ir[size_t(s)] <= r.br_pr[size_t(s)] + 1e-9);
    // The picks, played: worth br_ir exactly (brute force in the game's own buckets).
    const std::vector<double> pp = with_picks(*gm.tree, prof, s, r.ir_pick[size_t(s)]);
    const PickPost pk(g, post, s, r.ir_pick[size_t(s)]);
    const nlhe::Policy ppol{pp, &pk};
    const Brute bir(g, false);
    const auto ex2 = gs::mccfr::evaluate_exact(bir, bir.policy(ppol));
    CHECK_NEAR(ex2.value[size_t(s)], r.br_ir[size_t(s)], 1e-9);
    // And by the evaluator itself.
    nlhe::FlopsEvalOptions vo;
    vo.pr_best_response = false;
    vo.ir_sweeps = 0;
    CHECK_NEAR(ev.evaluate(ppol, vo).value[size_t(s)], r.br_ir[size_t(s)], 1e-9);
  }
  // The class values average to the seat's value; the class probabilities sum to 1.
  for (int s = 0; s < 2; ++s) {
    double v = 0, p = 0;
    for (int c = 0; c < 169; ++c)
      if (r.class_prob[size_t(s)][size_t(c)] > 0) {
        v += r.class_prob[size_t(s)][size_t(c)] * r.class_value[size_t(s)][size_t(c)];
        p += r.class_prob[size_t(s)][size_t(c)];
      }
    CHECK_NEAR(p, 1.0, 1e-12);
    CHECK_NEAR(v, r.value[size_t(s)], 1e-9);
  }
}

// Full ranges, two flops with unequal weights: the exact value equals the Monte Carlo mean of the game's own
// deals (deal() with the flop set, the profile enumerated preflop and sampled postflop) within 4 standard
// errors; the game is zero-sum without rake. The same numbers for 3 and 5 threads (bit for bit). 3 bb: the
// evaluator's cost is its river nodes (69 a flop here, 95 at 5 bb).
TEST(mc11c_flops_eval_full_ranges_and_threads) {
  Game gm(small_spot(300), {{cards3("Kd7h2c"), 1.0}, {cards3("9s8s8d"), 2.5}}, {4, 4, 4});
  const nlhe::PreflopGame& g = *gm.game;
  const std::vector<double> prof = mixed_profile(*gm.tree, 1);
  const MixedPost post(g, 2);
  const nlhe::Policy pol{prof, &post};
  nlhe::FlopsEvalOptions o;
  o.ir_sweeps = 1;
  gs::ThreadPool p3(gs::ThreadPoolOptions{3, 0, gs::ThreadQos::kUserInitiated});
  gs::ThreadPool p5(gs::ThreadPoolOptions{5, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator e3(g, &p3), e5(g, &p5);
  const nlhe::FlopsEval a = e3.evaluate(pol, o), b = e5.evaluate(pol, o);
  for (int s = 0; s < 2; ++s) {
    CHECK_EQ(a.value[size_t(s)], b.value[size_t(s)]);
    CHECK_EQ(a.br_pr[size_t(s)], b.br_pr[size_t(s)]);
    CHECK_EQ(a.br_ir[size_t(s)], b.br_ir[size_t(s)]);
  }
  CHECK(a.action_cfv == b.action_cfv);
  CHECK_NEAR(a.value[0] + a.value[1], 0.0, 1e-9);
  std::printf("  values %.4f / %.4f chips, NashConv PR %.3f, IR %.3f chips; %.2f s (3 threads)\n", a.value[0],
              a.value[1], a.nash_conv_pr(), a.nash_conv_ir(), a.seconds);
  // Monte Carlo over the game's deals.
  gs::mccfr::RngStream rng(99, 0, 0, gs::mccfr::RngPurpose::kTraversal);
  const auto& t = g.tree();
  double sum = 0, sum2 = 0;
  const int n = 200000;
  for (int i = 0; i < n; ++i) {
    nlhe::Deal d;
    g.deal(rng, d);
    // Walk: preflop sampled from the profile too (unbiased), postflop sampled.
    uint32_t node = 0;
    for (;;) {
      const auto& nd = t.node(node);
      if (nd.kind == gs::mccfr::NodeKind::kTerminal) break;
      if (nd.kind == gs::mccfr::NodeKind::kChance) {
        node = t.child(node, 0);
        continue;
      }
      double row[16];
      if (node < g.preflop_nodes()) {
        const rules::Node& rn = gm.tree->node(int32_t(node));
        const double* pr = prof.data() + size_t(169) * size_t(gm.tree->action_offset(rn.decision)) +
                           size_t(d.cls[size_t(rn.actor)]) * rn.num_edges;
        std::copy(pr, pr + rn.num_edges, row);
      } else {
        post.row(node, g.infoset_class(node, d), row);
      }
      double x = rng.uniform();
      uint32_t pick = 0;
      for (uint32_t k = 0; k < nd.num_children; ++k) {
        pick = k;
        x -= row[k];
        if (x < 0) break;
      }
      node = t.child(node, pick);
    }
    const double u = g.utility(node, 0, d);
    sum += u;
    sum2 += u * u;
  }
  const double mean = sum / n, se = std::sqrt((sum2 / n - mean * mean) / n);
  std::printf("  Monte Carlo seat 0: %.4f +- %.4f (exact %.4f)\n", mean, se, a.value[0]);
  CHECK(std::fabs(mean - a.value[0]) < 4 * se);
}

// A perfect-recall flop-set game (heads-up push/fold 10 bb, no postflop, one flop): CFR+ with the evaluator's own
// counterfactual action values converges, and its average's NashConv (both bounds, equal here: no buckets) falls
// toward 0; the abstract best response equals the perfect-recall one.
TEST(mc11c_flops_eval_zero_nashconv_at_full_width) {
  const std::array<double, 2> st{10, 10};
  const rules::RulesSpot spot = gs::pushfold::pushfold_spot(2, st, 0.0);
  rules::PreflopTree tree = gs::pushfold::compile_or_throw(spot);
  nlhe::GameSettings gsett;
  gsett.flops = {{cards3("Kd7h2c"), 1.0}};
  const nlhe::PreflopGame g(tree, gsett);
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator ev(g, &pool);
  const size_t P = size_t(169) * size_t(tree.counts().actions);
  std::vector<double> sigma(P), regret(P, 0.0), avg(P, 0.0);
  auto match = [&] {
    for (int32_t id : tree.decision_nodes()) {
      const rules::Node& nd = tree.node(id);
      for (int c = 0; c < 169; ++c) {
        const size_t b = size_t(169) * size_t(tree.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
        double s = 0;
        for (int a = 0; a < nd.num_edges; ++a) s += std::max(regret[b + size_t(a)], 0.0);
        for (int a = 0; a < nd.num_edges; ++a)
          sigma[b + size_t(a)] = s > 0 ? std::max(regret[b + size_t(a)], 0.0) / s : 1.0 / nd.num_edges;
      }
    }
  };
  nlhe::FlopsEvalOptions fast;
  fast.pr_best_response = false;
  fast.ir_sweeps = 0;
  double first_nc = 0, last_nc = 0;
  const int iters = 200;
  for (int it = 1; it <= iters; ++it) {
    match();
    const nlhe::FlopsEval r = ev.evaluate(nlhe::Policy{sigma, nullptr}, fast);
    const std::vector<double> reach = cv::own_reach(tree, sigma);
    for (int32_t id : tree.decision_nodes()) {
      const rules::Node& nd = tree.node(id);
      for (int c = 0; c < 169; ++c) {
        const size_t b = size_t(169) * size_t(tree.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
        double v = 0;
        for (int a = 0; a < nd.num_edges; ++a) v += sigma[b + size_t(a)] * r.action_cfv[b + size_t(a)];
        const double own = reach[size_t(id) * 2 * 169 + size_t(nd.actor) * 169 + size_t(c)];
        for (int a = 0; a < nd.num_edges; ++a) {
          regret[b + size_t(a)] = std::max(regret[b + size_t(a)] + r.action_cfv[b + size_t(a)] - v, 0.0);
          avg[b + size_t(a)] += double(it) * own * sigma[b + size_t(a)];
        }
      }
    }
    if (it == 1 || it == iters) {
      std::vector<double> norm = avg;
      for (int32_t id : tree.decision_nodes()) {
        const rules::Node& nd = tree.node(id);
        for (int c = 0; c < 169; ++c) {
          const size_t b = size_t(169) * size_t(tree.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
          double s = 0;
          for (int a = 0; a < nd.num_edges; ++a) s += norm[b + size_t(a)];
          for (int a = 0; a < nd.num_edges; ++a) norm[b + size_t(a)] = s > 0 ? norm[b + size_t(a)] / s : 0.5;
        }
      }
      nlhe::FlopsEvalOptions full;
      full.ir_sweeps = 1;
      const nlhe::FlopsEval e = ev.evaluate(nlhe::Policy{norm, nullptr}, full);
      const double nc = e.nash_conv_pr() / 100.0 * 1000.0;  // mbb
      std::printf("  CFR+ %3d iterations: NashConv %.4f mbb (abstract %.4f mbb), SB value %.3f mbb\n", it, nc,
                  e.nash_conv_ir() / 100.0 * 1000.0, e.value[1] / 100.0 * 1000.0);
      CHECK_NEAR(e.nash_conv_ir(), e.nash_conv_pr(), 1e-9);
      CHECK(e.br_pr[0] >= e.value[0] - 1e-9 && e.br_pr[1] >= e.value[1] - 1e-9);
      (it == 1 ? first_nc : last_nc) = nc;
    }
  }
  CHECK(last_nc < 0.02 * first_nc);
  CHECK(last_nc < 5.0);
}

// The distances: zero against themselves, symmetric, the edge set and weights well formed; EV distance zero against
// itself. Class values from pushfold_exact's evaluation average to the seats' values (the root actor's and the other
// seat's, whose first decision is below the root).
TEST(mc11c_distances) {
  const std::array<double, 2> st{10, 10};
  rules::PreflopTree tree = gs::pushfold::compile_or_throw(gs::pushfold::pushfold_spot(2, st, 0.0));
  const auto tables = gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables);
  const gs::pushfold::ClassGame cg(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
  gs::pushfold::SolveOptions so;
  so.max_iterations = 2000;
  const gs::pushfold::SolveResult ref = gs::pushfold::solve(cg, so);
  const std::vector<double> a = mixed_profile(tree, 4), b = mixed_profile(tree, 9);
  const cv::PreflopValues rv = cv::values_of(cg, ref.profile, ref.eval);
  for (int s = 0; s < 2; ++s) {
    double v = 0, p = 0;
    for (int c = 0; c < 169; ++c) {
      v += rv.class_prob[size_t(s)][size_t(c)] * rv.class_value[size_t(s)][size_t(c)];
      p += rv.class_prob[size_t(s)][size_t(c)];
    }
    std::printf("  seat %d: class-weighted value %.6f bb, evaluation %.6f bb\n", s, v / 100, ref.eval.value_bb[size_t(s)]);
    CHECK_NEAR(p, 1.0, 1e-9);
    CHECK_NEAR(v / 100.0, ref.eval.value_bb[size_t(s)], 1e-9);
  }
  cv::DistanceOptions o;
  const cv::DistanceBasis basis = cv::make_basis(tree, ref.profile, &rv, o);
  CHECK(basis.edge_by_values);
  double reach0 = basis.reach[0];
  CHECK_NEAR(reach0, 1.0, 1e-12);  // the root is always reached
  const cv::StrategyDistance self = cv::strategy_distance(tree, a, a, basis);
  CHECK_EQ(self.l1, 0.0);
  CHECK_EQ(self.l1_edge, 0.0);
  CHECK_EQ(self.worst_l1, 0.0);
  const cv::StrategyDistance ab = cv::strategy_distance(tree, a, b, basis), ba = cv::strategy_distance(tree, b, a, basis);
  CHECK(ab.l1 > 0);
  CHECK_EQ(ab.l1, ba.l1);
  CHECK_EQ(ab.l1_edge, ba.l1_edge);
  CHECK_EQ(ab.worst_l1, ba.worst_l1);
  CHECK(ab.l1 <= 2.0 && ab.worst_l1 <= 2.0);
  std::printf("  a vs b: L1 %.4f, edge L1 %.4f (edge share %.4f), worst %.3f at %s\n", ab.l1, ab.l1_edge,
              ab.edge_share, ab.worst_l1, ab.worst.c_str());
  // The exact solution against itself and against a mixed profile, in EVs.
  const cv::PreflopValues av = cv::values_of(cg, a, gs::pushfold::evaluate_exact(cg, a));
  const cv::EvDistance e0 = cv::ev_distance(tree, ref.profile, rv, ref.profile, rv, basis, 100);
  CHECK_EQ(e0.mean_abs_mbb, 0.0);
  CHECK_EQ(e0.node_mean_abs_mbb, 0.0);
  const cv::EvDistance e1 = cv::ev_distance(tree, a, av, ref.profile, rv, basis, 100);
  const cv::EvDistance e2 = cv::ev_distance(tree, ref.profile, rv, a, av, basis, 100);
  CHECK(e1.mean_abs_mbb > 0);
  CHECK_NEAR(e1.mean_abs_mbb, e2.mean_abs_mbb, 1e-9);
  CHECK_NEAR(e1.node_mean_abs_mbb, e2.node_mean_abs_mbb, 1e-9);
  std::printf("  EV distance of a mixed profile: %.2f mbb (worst %.1f %s), node %.2f mbb\n", e1.mean_abs_mbb,
              e1.max_abs_mbb, e1.worst.c_str(), e1.node_mean_abs_mbb);
  // Without values the edge set is the reference's mixed classes.
  const cv::DistanceBasis mixb = cv::make_basis(tree, ref.profile, nullptr, o);
  CHECK(!mixb.edge_by_values);
}

// ES on a flop-set blueprint: deterministic mode with one seed gives the same tables at 1 and 4 threads and
// on a repeat of the same run; another seed differs; the flop-set evaluator's values of the average (preflop
// profile and postflop rows copied out of the engine) are the same, bit for bit, for the 1- and 4-thread
// runs, whose tables are, and differ for the other seed. The evaluator's passes are the test's time: its
// value pass only (the best responses read the same tables; mc11c_flops_eval_full_ranges_and_threads checks
// them across thread counts), and the repeat is held to its tables alone.
TEST(mc11c_es_on_flop_set_deterministic) {
  Game gm(small_spot(500), {{cards3("Kd7h2c"), 1.0}}, {4, 4, 4});
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator ev(*gm.game, &pool);
  nlhe::FlopsEvalOptions value_only;
  value_only.pr_best_response = false;
  value_only.ir_sweeps = 0;
  struct Out {
    uint64_t hash;
    std::vector<double> profile;
    std::vector<float> post;
    nlhe::FlopsEval eval;
  };
  auto run = [&](uint64_t seed, int threads, const nlhe::FlopsEvalOptions* opt) {
    gs::mccfr::TrainerOptions o = nlhe::default_options(true);
    o.mode = gs::mccfr::Mode::kDeterministic;
    o.seed = seed;
    o.iterations_per_round = 1024;
    o.batch = 128;
    o.epoch_iterations = 4 * 1024;
    nlhe::Engine e(rules::PreflopTree(*gm.tree), gm.game->settings(), nullptr, o, threads);
    e.run_rounds(4);
    Out out{e.store_hash(), e.average_profile(), {}, {}};
    const nlhe::TablePolicy post = nlhe::TablePolicy::of_engine(e);
    out.post = post.rows();
    if (opt) out.eval = ev.evaluate(nlhe::Policy{out.profile, &post}, *opt);
    return out;
  };
  const Out a = run(3, 1, &value_only), b = run(3, 4, &value_only), a2 = run(3, 1, nullptr),
            c = run(4, 2, &value_only);
  CHECK_EQ(a.hash, b.hash);
  CHECK_EQ(a.hash, a2.hash);
  CHECK(a.hash != c.hash);
  CHECK(a.profile == b.profile);
  CHECK(a.profile == a2.profile);
  CHECK(a.post == b.post);
  CHECK(a.post == a2.post);
  for (int s = 0; s < 2; ++s) {
    CHECK_EQ(b.eval.value[size_t(s)], a.eval.value[size_t(s)]);
    CHECK(b.eval.class_value[size_t(s)] == a.eval.class_value[size_t(s)]);
  }
  CHECK(b.eval.action_cfv == a.eval.action_cfv);
  CHECK(c.eval.value[0] != a.eval.value[0]);
  std::printf("  seed 3: value %.6f chips; seed 4: value %.6f\n", a.eval.value[0], c.eval.value[0]);
}

// Game (c)'s distance weights account for the flop's card removal: the basis built with the evaluator's joint class
// distribution weights (decision, class) by exactly P(actor holds c) x own reach x P(opponent reaches | c) as the
// evaluator computes them, and differs from the full deck's where the flop blocks a class (AA on 3c Kc Ad: 3 of
// 1,176 hands, not 6 of 1,326).
TEST(mc11c_basis_weights_flop_set) {
  const std::array<double, 2> st{10, 10};
  rules::PreflopTree tree = gs::pushfold::compile_or_throw(gs::pushfold::pushfold_spot(2, st, 0.0));
  nlhe::GameSettings gsett;
  gsett.flops = {{cards3("3cKcAd"), 1.0}};
  const nlhe::PreflopGame g(tree, gsett);
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator fe(g, &pool);
  const std::vector<double> prof = mixed_profile(tree, 7);
  nlhe::FlopsEvalOptions fast;
  fast.pr_best_response = false;
  fast.ir_sweeps = 0;
  const nlhe::FlopsEval ev = fe.evaluate(nlhe::Policy{prof, nullptr}, fast);
  const std::vector<double>& pp = fe.class_pair_prob();
  CHECK_EQ(pp.size(), size_t(169 * 169));
  // Sums to 1; its marginals are the evaluator's class probabilities.
  double tot = 0;
  for (double x : pp) tot += x;
  CHECK_NEAR(tot, 1.0, 1e-12);
  for (int c = 0; c < 169; ++c) {
    double m0 = 0, m1 = 0;
    for (int o = 0; o < 169; ++o) {
      m0 += pp[size_t(c) * 169 + size_t(o)];
      m1 += pp[size_t(o) * 169 + size_t(c)];
    }
    CHECK_NEAR(m0, ev.class_prob[0][size_t(c)], 1e-14);
    CHECK_NEAR(m1, ev.class_prob[1][size_t(c)], 1e-14);
  }
  int aa = -1;
  for (int c = 0; c < 169; ++c)
    if (gs::hand_class_name(c) == "AA") aa = c;
  CHECK(aa >= 0);
  CHECK_NEAR(ev.class_prob[0][size_t(aa)], 3.0 / 1176.0, 1e-14);
  // The basis against the evaluator's own reach decomposition, at every decision and class.
  cv::DistanceOptions o;
  const cv::DistanceBasis b = cv::make_basis(tree, prof, nullptr, o, pp);
  const cv::DistanceBasis full = cv::make_basis(tree, prof, nullptr, o);
  const std::vector<double> reach = cv::own_reach(tree, prof);
  double worst = 0;
  int checked = 0;
  for (int32_t n : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(n);
    const size_t d = size_t(nd.decision);
    for (int c = 0; c < 169; ++c) {
      const double own = reach[size_t(n) * 2 * 169 + size_t(nd.actor) * 169 + size_t(c)];
      const double om = ev.opp_mass[d * 169 + size_t(c)];
      const double want = ev.class_prob[size_t(nd.actor)][size_t(c)] * own * om;
      worst = std::max(worst, std::fabs(b.weight[d * 169 + size_t(c)] - want));
      if (ev.class_prob[size_t(nd.actor)][size_t(c)] > 0)
        worst = std::max(worst, std::fabs(b.class_reach[d * 169 + size_t(c)] - own * om));
      ++checked;
    }
  }
  std::printf("  %d (decision, class) weights against the evaluator: max |diff| %.3g; root AA %.6f (full deck %.6f)\n",
              checked, worst, b.weight[size_t(aa)], full.weight[size_t(aa)]);
  CHECK(worst < 1e-12);  // class_reach is up to 1; the sums run in different orders
  CHECK_NEAR(b.reach[0], 1.0, 1e-12);
  CHECK_NEAR(b.weight[size_t(aa)], 3.0 / 1176.0, 1e-14);  // the root: P(SB holds AA) with the flop's removal
  CHECK_NEAR(full.weight[size_t(aa)], 6.0 / 1326.0, 1e-14);
  // A wrong-size table is refused.
  bool threw = false;
  try {
    const std::vector<double> bad(10, 0.0);
    (void)cv::make_basis(tree, prof, nullptr, o, bad);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// The harness's snapshot schedule: a snapshot stands for the last schedule point its budget reached, and seed pairs
// are matched by that point, not by snapshot order. The review's case: two seeds whose steps cross different sets of
// points (0.082 s and 0.072 s a step on a 12-point schedule from 0.05 s to 3 s) take different numbers of
// snapshots; pairing by order would compare different budgets, pairing by point never does.
TEST(mc11c_schedule_pairs_by_point) {
  const std::vector<double> sched = cv::snapshot_schedule(0.05, 3.0, 12);
  CHECK_EQ(sched.size(), size_t(12));
  CHECK_NEAR(sched.front(), 0.05, 1e-15);
  CHECK_NEAR(sched.back(), 3.0, 1e-12);
  for (size_t i = 1; i < sched.size(); ++i) CHECK(sched[i] > sched[i - 1]);
  struct Run {
    std::vector<int> points;
    std::vector<double> at;  // progress at each snapshot
  };
  auto drive = [&](std::vector<double> steps) {  // step sizes, the last repeated
    Run r;
    double x = 0;
    size_t k = 0;
    r.points = cv::run_schedule(
        sched, [&] { return x; }, [&] { x += steps[std::min(k++, steps.size() - 1)]; },
        [&](int) { r.at.push_back(x); });
    return r;
  };
  const Run a = drive({0.082}), b = drive({0.072}), huge = drive({10.0}), fine = drive({0.001});
  for (const Run* r : {&a, &b, &huge, &fine}) {
    CHECK_EQ(r->points.size(), r->at.size());
    CHECK_EQ(r->points.back(), 11);
    for (size_t i = 0; i < r->points.size(); ++i) {
      const int p = r->points[i];
      if (i > 0) CHECK(p > r->points[i - 1]);
      CHECK(r->at[i] >= sched[size_t(p)]);  // the snapshot's budget is in [sched[p], sched[p + 1])
      if (p + 1 < int(sched.size())) CHECK(r->at[i] < sched[size_t(p) + 1]);
    }
  }
  CHECK_EQ(huge.points.size(), size_t(1));
  CHECK_EQ(fine.points.size(), size_t(12));  // small steps: every point
  CHECK(a.points != b.points);               // the case of the review: the seeds skip different points
  bool order_misaligned = false;
  for (size_t i = 0; i < std::min(a.points.size(), b.points.size()); ++i)
    order_misaligned = order_misaligned || a.points[i] != b.points[i];
  CHECK(order_misaligned);  // pairing by order would compare different budgets
  const auto pairs = cv::pair_by_point(a.points, b.points);
  size_t common = 0;
  for (int p : a.points) common += std::count(b.points.begin(), b.points.end(), p) ? 1 : 0;
  CHECK_EQ(pairs.size(), common);
  for (const auto& [i, j] : pairs) CHECK_EQ(a.points[i], b.points[j]);
  std::printf("  points 0.082 s steps:");
  for (int p : a.points) std::printf(" %d", p);
  std::printf("; 0.072 s steps:");
  for (int p : b.points) std::printf(" %d", p);
  std::printf("; %zu pairs\n", pairs.size());
  // Ascending pairs; a run against itself pairs every snapshot.
  for (size_t k = 1; k < pairs.size(); ++k) CHECK(pairs[k][0] > pairs[k - 1][0] && pairs[k][1] > pairs[k - 1][1]);
  CHECK_EQ(cv::pair_by_point(a.points, a.points).size(), a.points.size());
}

// Game (d)'s values: MC19's sampled root values, as values_of_root turns them into game values (blinds subtracted),
// agree with pushfold_exact's exact class values and root action values within their standard errors (push/fold
// 10 bb, a mixed profile).
TEST(mc11c_root_values_match_exact) {
  const std::array<double, 2> st{10, 10};
  rules::PreflopTree tree = gs::pushfold::compile_or_throw(gs::pushfold::pushfold_spot(2, st, 0.0));
  const auto tables = gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables);
  const gs::pushfold::ClassGame cg(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
  const std::vector<double> prof = mixed_profile(tree, 6);
  const cv::PreflopValues ex = cv::values_of(cg, prof, gs::pushfold::evaluate_exact(cg, prof));
  const nlhe::PreflopGame g(tree, nlhe::GameSettings{});
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  nlhe::ValueOptions vo;
  vo.max_deals = int64_t(1) << 19;
  const int32_t root = 0;
  const nlhe::NodeValues nv = nlhe::node_values(g, nlhe::Policy{prof, nullptr}, std::span<const int32_t>(&root, 1), {},
                                                vo, 11, &pool);
  const cv::PreflopValues mv = cv::values_of_root(g, nv);
  int n = 0, far = 0;
  double zmax = 0;
  auto cmp = [&](double a, double b, double se) {
    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(se) || se <= 0) return;
    const double z = std::fabs(a - b) / se;
    ++n;
    far += z > 4.5 ? 1 : 0;
    zmax = std::max(zmax, z);
  };
  for (int s = 0; s < 2; ++s)
    for (int c = 0; c < 169; ++c)
      cmp(mv.class_value[size_t(s)][size_t(c)], ex.class_value[size_t(s)][size_t(c)],
          mv.class_se[size_t(s)][size_t(c)]);
  const int nclass = n;
  for (size_t i = 0; i < mv.action_ev.size(); ++i) cmp(mv.action_ev[i], ex.action_ev[i], mv.action_se[i]);
  std::printf("  %d class values, %d root action values compared; max |z| %.2f, %d beyond 4.5\n", nclass, n - nclass,
              zmax, far);
  CHECK(nclass > 300);
  CHECK(n - nclass >= 150);  // the push values (folding is exact: SE 0, skipped)
  CHECK(far <= 1);
}
