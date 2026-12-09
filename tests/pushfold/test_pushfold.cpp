// pushfold_exact, the exact and sampled evaluators and .pfref (MC5; docs/design/mc5.md §5).
//
// The class-level algebra (pots, side pots, antes, both terminal models, the three-way contractions) is
// checked against gs_mccfr's evaluate_exact, which walks the same public tree deal by deal, on a small
// synthetic deck whose class tables are enumerated here: values, best responses and NashConv must agree to
// rounding. The real heads-up tables (committed) give the V1 references of preflop_scope.md §6; the sampled
// evaluator is checked against the exact one on heads-up spots. Three-way checks on the real tables need the
// cached tables and live in the opt-in CTests (tests/pushfold/CMakeLists.txt).
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <random>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/pushfold/sampled.hpp"
#include "gpusolver/thread_pool.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using namespace gs::pushfold;
namespace rules = gs::mccfr::rules;

namespace {

const fs::path kHuTable = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity" / "hu_class.gseq";

// ---------------------------------------------------------------------------------------------------------
// A synthetic deck: kRanks ranks x kSuits suits, one hole card per seat, one board card. A hole that pairs
// the board beats every unpaired hole; otherwise the higher rank wins; equal strengths tie. Class = rank.

constexpr int kRanks = 4, kSuits = 2, kDeck = kRanks * kSuits;
int rank_of(int card) { return card / kSuits; }
uint16_t strength(int card, int board) {
  return uint16_t(rank_of(card) == rank_of(board) ? 100 + rank_of(card) : 1 + rank_of(card));
}

ClassTables toy_tables() {
  constexpr int K = kRanks;
  ClassTables t;
  t.classes = K;
  t.w2.assign(K * K, 0.0);
  t.eq2.assign(K * K, 0.0);
  t.w3.assign(K * K * K, 0.0);
  t.s3.assign(K * K * K, 0.0);
  t.d3.assign(K * K * K, 0.0);
  std::vector<double> e2sum(K * K, 0.0), s3sum(K * K * K, 0.0), d3sum(K * K * K, 0.0);
  for (int x = 0; x < kDeck; ++x)
    for (int y = 0; y < kDeck; ++y) {
      if (y == x) continue;
      const int i = rank_of(x), j = rank_of(y);
      t.w2[i * K + j] += 1;
      for (int b = 0; b < kDeck; ++b) {
        if (b == x || b == y) continue;
        const uint16_t sx = strength(x, b), sy = strength(y, b);
        e2sum[i * K + j] += (sx > sy ? 1.0 : sx == sy ? 0.5 : 0.0) / double(kDeck - 2);
      }
      for (int z = 0; z < kDeck; ++z) {
        if (z == x || z == y) continue;
        const int k = rank_of(z);
        const int idx = (i * K + j) * K + k;
        t.w3[idx] += 1;
        for (int b = 0; b < kDeck; ++b) {
          if (b == x || b == y || b == z) continue;
          const uint16_t sx = strength(x, b), sy = strength(y, b), sz = strength(z, b);
          const uint16_t best = std::max({sx, sy, sz});
          const int winners = (sx == best) + (sy == best) + (sz == best);
          s3sum[idx] += (sx == best ? 1.0 / winners : 0.0) / double(kDeck - 3);
          d3sum[idx] += (sx > sy ? 1.0 : sx == sy ? 0.5 : 0.0) / double(kDeck - 3);
        }
      }
    }
  for (int i = 0; i < K * K; ++i) t.eq2[i] = t.w2[i] > 0 ? e2sum[i] / t.w2[i] : 0.5;
  for (int i = 0; i < K * K * K; ++i) {
    t.s3[i] = s3sum[i];  // already weighted: a sum over the deals of the class triple
    t.d3[i] = d3sum[i];
  }
  t.provenance = "toy deck";
  return t;
}

// The same game deal by deal, as a gs_mccfr EnumerableGame over the compiled tree (node ids preserved).
struct ToyGame {
  struct Deal {
    int card[3] = {0, 0, 0};
    int board = 0;
  };
  const rules::PreflopTree* pt;
  const ClassTables* tables;
  TerminalModel model;
  std::vector<TerminalInfo> terms;
  std::vector<int32_t> term_of;
  gs::mccfr::PublicTree tree_;

  ToyGame(const rules::PreflopTree& t, const ClassTables& tb, TerminalModel m)
      : pt(&t), tables(&tb), model(m), terms(terminal_infos(t)) {
    term_of.assign(t.size(), -1);
    for (size_t i = 0; i < terms.size(); ++i) term_of[size_t(terms[i].node)] = int32_t(i);
    const uint32_t all = (1u << t.seats()) - 1;
    for (int32_t id = 0; id < int32_t(t.size()); ++id) {
      const rules::Node& nd = t.node(id);
      gs::mccfr::PublicNode pn;
      pn.exited = ~uint32_t(nd.live_mask) & all;
      if (nd.kind == rules::NodeKind::kDecision) {
        pn.kind = gs::mccfr::NodeKind::kDecision;
        pn.actor = uint8_t(nd.actor);
        pn.num_children = nd.num_edges;
        pn.num_classes = uint32_t(tb.classes);
        pn.average = gs::mccfr::AverageKind::kPass;
      } else {
        pn.kind = gs::mccfr::NodeKind::kTerminal;
      }
      const uint32_t got = tree_.add(pn);
      if (got != uint32_t(id)) throw std::logic_error("node order");
    }
    for (int32_t id = 0; id < int32_t(t.size()); ++id) {
      const auto edges = t.edges(id);
      if (t.node(id).kind != rules::NodeKind::kDecision) continue;
      for (size_t a = 0; a < edges.size(); ++a)
        tree_.set_child(uint32_t(id), uint32_t(a), uint32_t(edges[a].child));
    }
  }
  int num_players() const { return pt->seats(); }
  const gs::mccfr::PublicTree& tree() const { return tree_; }
  void deal(gs::mccfr::RngStream&, Deal&) const {}
  uint32_t infoset_class(uint32_t node, Deal& d) const {
    return uint32_t(rank_of(d.card[pt->node(int32_t(node)).actor]));
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  double utility(uint32_t node, int p, Deal& d) const {
    const int n = pt->seats();
    if (pt->node(int32_t(node)).kind == rules::NodeKind::kDecision)  // p has folded here
      return -double(pt->commit(int32_t(node))[size_t(p)] + pt->dead()[size_t(p)]);
    const TerminalInfo& ti = terms[size_t(term_of[node])];
    uint16_t ranks[3];
    for (int s = 0; s < n; ++s) ranks[s] = strength(d.card[s], d.board);
    if (model == TerminalModel::kTrueGame || n == 2)
      return terminal_utility(ti, p, std::span<const uint16_t>(ranks, size_t(n)));
    // independent_classes: a pot of two seats pays the heads-up class equity of the pair.
    double u = ti.fixed[size_t(p)];
    for (const ContestedPot& pot : ti.contested) {
      if (!((pot.eligible >> p) & 1)) continue;
      if (std::popcount(pot.eligible) == 2) {
        const int q = std::countr_zero(pot.eligible & ~(1u << p));
        u += pot.amount *
             tables->eq2[size_t(rank_of(d.card[p])) * tables->classes + size_t(rank_of(d.card[q]))];
      } else {
        const uint16_t best = std::max({ranks[0], ranks[1], ranks[2]});
        const int w = (ranks[0] == best) + (ranks[1] == best) + (ranks[2] == best);
        if (ranks[p] == best) u += pot.amount / w;
      }
    }
    return u;
  }
  template <class F>
  void for_each_deal(F&& f) const {
    const int n = pt->seats();
    double count = 0;
    Deal d;
    auto rec = [&](auto&& self, int s, uint32_t used, bool counting) -> void {
      if (s == n) {
        for (int b = 0; b < kDeck; ++b) {
          if (used >> b & 1) continue;
          if (counting) {
            count += 1;
          } else {
            d.board = b;
            f(d, 1.0 / count);
          }
        }
        return;
      }
      for (int c = 0; c < kDeck; ++c) {
        if (used >> c & 1) continue;
        d.card[s] = c;
        self(self, s + 1, used | (1u << c), counting);
      }
    };
    rec(rec, 0, 0, true);
    rec(rec, 0, 0, false);
  }
};

std::vector<double> random_profile(const rules::PreflopTree& tree, int K, uint32_t seed) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> u(0.0, 1.0);
  std::vector<double> p = uniform_profile(tree, K);
  for (size_t d = 0; d < tree.decision_nodes().size(); ++d) {
    const size_t k = tree.node(tree.decision_nodes()[d]).num_edges;
    double* row = p.data() + size_t(tree.action_offset(int32_t(d))) * size_t(K);
    for (int c = 0; c < K; ++c) {
      double s = 0;
      for (size_t a = 0; a < k; ++a) s += (row[size_t(c) * k + a] = u(rng));
      for (size_t a = 0; a < k; ++a) row[size_t(c) * k + a] /= s;
    }
  }
  return p;
}

void check_against_mccfr(const rules::PreflopTree& tree, TerminalModel model, uint32_t seed) {
  const ClassTables tb = toy_tables();
  const ClassGame game(tree, tb, model);
  const ToyGame toy(tree, tb, model);
  const std::vector<double> prof = random_profile(tree, tb.classes, seed);
  const Evaluation ev = evaluate_exact(game, prof);
  const auto ref = gs::mccfr::evaluate_exact(toy, [&](uint32_t node, uint32_t cls, double* out) {
    const size_t k = tree.node(int32_t(node)).num_edges;
    const double* row = prof.data() +
                        size_t(tree.action_offset(tree.node(int32_t(node)).decision)) * size_t(tb.classes) +
                        cls * k;
    std::copy(row, row + k, out);
  });
  const double bb = double(tree.spot().bb);
  for (int s = 0; s < tree.seats(); ++s) {
    CHECK_NEAR(ev.value_bb[size_t(s)], ref.value[size_t(s)] / bb, 1e-11);
    CHECK_NEAR(ev.best_response_bb[size_t(s)], ref.best_response[size_t(s)] / bb, 1e-11);
  }
  CHECK_NEAR(ev.nash_conv_bb, ref.nash_conv / bb, 1e-11);
  CHECK(ev.nash_conv_bb > 1e-3);  // a random profile is far from equilibrium
  double sum = 0;
  for (const double v : ev.value_bb) sum += v;
  CHECK_NEAR(sum, 0.0, 1e-12);
}

const gs::equity::HuClassTable& hu_table() {
  static const gs::equity::HuClassTable t = gs::equity::read_hu_class(kHuTable);
  return t;
}
const ClassTables& hu_tables() {
  static const ClassTables t = tables_from_equity(hu_table(), nullptr, nullptr, "hu_class");
  return t;
}

// A seat's utility at a terminal by pot layering, written independently of gs::build_pots: one layer per
// distinct commitment level, the antes in the first, each layer split among the live seats that reached it
// with the best rank (a fold terminal: its one live seat takes everything).
double layered_utility(const rules::PreflopTree& tree, int32_t id, int seat,
                       std::span<const uint16_t> ranks) {
  const int n = tree.seats();
  const auto commit = tree.commit(id);
  const auto dead = tree.dead();
  const uint32_t live = tree.node(id).live_mask;
  std::vector<int64_t> levels;
  for (int s = 0; s < n; ++s)
    if (commit[size_t(s)] > 0) levels.push_back(commit[size_t(s)]);
  std::sort(levels.begin(), levels.end());
  levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
  double won = 0, antes = 0;
  for (int s = 0; s < n; ++s) antes += double(dead[size_t(s)]);
  int64_t prev = 0;
  for (size_t l = 0; l < levels.size(); ++l) {
    const int64_t L = levels[l];
    double amount = l == 0 ? antes : 0.0;
    std::vector<int> elig;
    for (int s = 0; s < n; ++s) {
      amount += double(std::min(commit[size_t(s)], L) - std::min(commit[size_t(s)], prev));
      if (((live >> s) & 1) && commit[size_t(s)] >= L) elig.push_back(s);
    }
    prev = L;
    if (elig.size() == 1) {
      if (elig[0] == seat) won += amount;
      continue;
    }
    uint16_t best = 0;
    for (const int s : elig) best = std::max(best, ranks[size_t(s)]);
    int winners = 0;
    bool mine = false;
    for (const int s : elig)
      if (ranks[size_t(s)] == best) {
        ++winners;
        mine |= s == seat;
      }
    if (mine) won += amount / double(winners);
  }
  return won - double(commit[size_t(seat)]) - double(dead[size_t(seat)]);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------

TEST(pushfold_terminals_pots_and_zero_sum) {
  // 3 seats SB 5bb, BB 8bb, BTN 3bb (+ 0.25bb antes each): the all-in of all three has a main pot of 3 x 3bb
  // + antes, a side pot of 2 x 2bb between SB and BB, and BB's last 3bb returned.
  const std::vector<double> st{5, 8, 3};
  const rules::PreflopTree tree = compile_or_throw(pushfold_spot(3, st, 0.25));
  const auto terms = terminal_infos(tree);
  CHECK_EQ(terms.size(), size_t(7));
  int showdowns = 0;
  for (const auto& t : terms) {
    double total = 0;
    for (int s = 0; s < 3; ++s) total += t.fixed[size_t(s)];
    for (const auto& p : t.contested) total += p.amount;
    CHECK_NEAR(total, 0.0, 1e-9);
    if (!t.showdown) continue;
    ++showdowns;
    if (t.live == 7) {
      CHECK_EQ(t.contested.size(), size_t(2));
      CHECK_NEAR(t.contested[0].amount, 3 * 300.0 + 75.0, 1e-9);
      CHECK_NEAR(t.contested[1].amount, 2 * 200.0, 1e-9);
      CHECK_EQ(t.contested[1].eligible, gs::SeatMask(3));
      CHECK_NEAR(t.fixed[1], 300.0 - 825.0, 1e-9);  // BB: 300 returned, 800 committed + 25 ante
    }
  }
  CHECK_EQ(showdowns, 4);
  // terminal_utility splits ties exactly.
  const auto& all =
      *std::find_if(terms.begin(), terms.end(), [](const TerminalInfo& t) { return t.live == 7; });
  const uint16_t tie[3] = {5, 5, 5};
  double s = 0;
  for (int p = 0; p < 3; ++p) s += terminal_utility(all, p, tie);
  CHECK_NEAR(s, 0.0, 1e-9);
  CHECK_NEAR(terminal_utility(all, 2, tie), 975.0 / 3 - 325.0, 1e-9);
}

TEST(pushfold_class_model_matches_deal_walk_hu) {
  for (const double S : {2.0, 6.0}) {
    const std::vector<double> st{S, S};
    check_against_mccfr(compile_or_throw(pushfold_spot(2, st, 0.0)), TerminalModel::kTrueGame, 1);
  }
  const std::vector<double> st{3, 7};  // unequal: the deeper stack's excess is returned
  check_against_mccfr(compile_or_throw(pushfold_spot(2, st, 0.5)), TerminalModel::kTrueGame, 2);
}

TEST(pushfold_class_model_matches_deal_walk_three_seats) {
  // Equal stacks; side pots both ways (short button, short small blind); antes; both terminal models.
  const std::vector<std::vector<double>> stacks{{4, 4, 4}, {5, 8, 3}, {3, 5, 8}, {6, 2, 6}};
  uint32_t seed = 10;
  for (const auto& st : stacks)
    for (const double ante : {0.0, 0.25})
      for (const TerminalModel m : {TerminalModel::kTrueGame, TerminalModel::kIndependentClasses})
        check_against_mccfr(compile_or_throw(pushfold_spot(3, st, ante)), m, seed++);
}

TEST(pushfold_solver_converges_on_the_toy_deck) {
  const ClassTables tb = toy_tables();
  // Two seats (zero-sum, two players: CFR converges). This coarse deck converges slowly (about 1/T: linear
  // CFR 1.8e-5 bb at 3,000 iterations, 1.7e-6 at 30,000), much more slowly than the 169-class games.
  {
    const std::vector<double> st{3, 7};
    const rules::PreflopTree tree = compile_or_throw(pushfold_spot(2, st, 0.5));
    const ClassGame game(tree, tb, TerminalModel::kTrueGame);
    const double start = evaluate_exact(game, uniform_profile(tree, tb.classes)).nash_conv_bb;
    SolveOptions o;
    o.max_iterations = 3000;
    CHECK(solve(game, o).eval.nash_conv_bb < 1e-4 * start);
    o.algorithm = Algorithm::kCfrPlus;
    CHECK(solve(game, o).eval.nash_conv_bb < 1e-4 * start);
    o.algorithm = Algorithm::kDcfr;
    o.alpha = o.beta = o.gamma = 1;  // linear CFR
    const double at3k = solve(game, o).eval.nash_conv_bb;
    o.max_iterations = 30000;
    const double at30k = solve(game, o).eval.nash_conv_bb;
    CHECK(at30k < at3k / 5);
  }
  // Three seats: no convergence guarantee (preflop_scope.md §6); on this four-class deck DCFR stalls at about
  // 2e-5 bb from 1 bb (uniform), while the 169-class games reach 1e-7 (mc5.md §6). The check is that the
  // three-seat update path drives NashConv down by four orders of magnitude, in both terminal models.
  for (const TerminalModel m : {TerminalModel::kTrueGame, TerminalModel::kIndependentClasses}) {
    const std::vector<double> st{5, 8, 3};
    const rules::PreflopTree tree = compile_or_throw(pushfold_spot(3, st, 0.25));
    const ClassGame game(tree, tb, m);
    const double start = evaluate_exact(game, uniform_profile(tree, tb.classes)).nash_conv_bb;
    SolveOptions o;
    o.max_iterations = 3000;
    const SolveResult r = solve(game, o);
    CHECK(start > 0.5);
    CHECK(r.eval.nash_conv_bb < 1e-4 * start);
    // The solver's own evaluation equals an independent one of its profile.
    CHECK_NEAR(evaluate_exact(game, r.profile).nash_conv_bb, r.eval.nash_conv_bb, 1e-15);
  }
}

// V1 (preflop_scope.md §6): exact HU push/fold on the committed exact tables. The plan's table was computed
// on the portfolio's quantized tables; own tables must agree within 1e-5 bb and 0.05 pp.
TEST(pushfold_hu_references_v1) {
  struct Ref {
    double S, ante, sb_value, push, call;
  };
  const Ref refs[] = {{5, 0, +0.056201, 71.48, 62.07},
                      {10, 0, -0.045371, 58.28, 37.38},
                      {15, 0, -0.127227, 45.65, 28.55},
                      {20, 0, -0.183190, 40.24, 21.73},
                      {10, 0.125, -0.052571, 61.61, 41.92}};
  gs::ThreadPoolOptions po;
  po.num_threads = 2;
  gs::ThreadPool pool(po);
  double prev_push = 101;
  for (const Ref& r : refs) {
    const std::vector<double> st{r.S, r.S};
    const rules::PreflopTree tree = compile_or_throw(pushfold_spot(2, st, r.ante, r.ante > 0 ? 1000 : 100));
    const ClassGame game(tree, hu_tables(), TerminalModel::kTrueGame);
    SolveOptions o;
    o.max_iterations = 10000;
    o.pool = &pool;
    const SolveResult res = solve(game, o);
    CHECK(res.eval.nash_conv_bb <= 1e-7);
    CHECK_NEAR(res.eval.value_bb[1], r.sb_value, 1e-5);  // seat 1 = SB (the button)
    CHECK_NEAR(res.eval.value_bb[0] + res.eval.value_bb[1], 0.0, 1e-12);
    const auto& dec = tree.decision_nodes();
    const std::span<const double> prof(res.profile);
    const double push = range_pct(prof.subspan(size_t(tree.action_offset(0)) * kClasses, 2 * kClasses), 2, 1);
    const double call = range_pct(prof.subspan(size_t(tree.action_offset(1)) * kClasses, 2 * kClasses), 2, 1);
    CHECK_NEAR(push, r.push, 0.05);
    CHECK_NEAR(call, r.call, 0.05);
    CHECK_EQ(dec.size(), size_t(2));
    // AA (class 0) always pushes and calls.
    CHECK(prof[size_t(tree.action_offset(0)) * kClasses + 0 * 2 + 1] > 1 - 1e-9);
    CHECK(prof[size_t(tree.action_offset(1)) * kClasses + 0 * 2 + 1] > 1 - 1e-9);
    if (r.ante == 0) {
      CHECK(push < prev_push);  // monotone in the stack
      prev_push = push;
    }
  }
}

TEST(pushfold_sampled_matches_exact_hu) {
  gs::ThreadPoolOptions po;
  po.num_threads = 4;
  gs::ThreadPool pool(po);
  const std::vector<double> st{8, 8};
  const rules::PreflopTree tree = compile_or_throw(pushfold_spot(2, st, 0.0));
  const ClassGame game(tree, hu_tables(), TerminalModel::kTrueGame);
  SolveOptions o;
  o.max_iterations = 2000;
  const SolveResult eq = solve(game, o);
  // A profile far from equilibrium too: the SB pushes everything, the BB calls with the top 20% by value.
  std::vector<double> bad = eq.profile;
  for (int c = 0; c < kClasses; ++c) {
    bad[size_t(tree.action_offset(0)) * kClasses + size_t(c) * 2 + 0] = 0;
    bad[size_t(tree.action_offset(0)) * kClasses + size_t(c) * 2 + 1] = 1;
  }
  for (const std::vector<double>* prof : {&eq.profile, static_cast<const std::vector<double>*>(&bad)}) {
    const Evaluation ex = evaluate_exact(game, *prof);
    SampledOptions so;
    so.select_deals = 1 << 19;
    so.evaluate_deals = 1 << 19;
    so.pool = &pool;
    so.seed = 7;
    const SampledResult s = evaluate_sampled(tree, *prof, so);
    for (int p = 0; p < 2; ++p) {
      CHECK_NEAR(s.seats[size_t(p)].value_bb, ex.value_bb[size_t(p)],
                 4 * s.seats[size_t(p)].value_se_bb + 1e-12);
      // The phase-B gain estimates the gain of a (near) best response: at most the exact gain plus noise, and
      // close to it when the gain is large (a wrong pick only costs where actions are near-indifferent).
      CHECK(s.seats[size_t(p)].gain_bb <= ex.gain_bb[size_t(p)] + 4 * s.seats[size_t(p)].gain_se_bb + 1e-12);
      CHECK(s.seats[size_t(p)].gain_bb >= ex.gain_bb[size_t(p)] - 4 * s.seats[size_t(p)].gain_se_bb - 2e-3);
      // The upper confidence bound (95 %, jointly) holds.
      CHECK(s.seats[size_t(p)].gain_ucb_bb >= ex.gain_bb[size_t(p)]);
    }
    // Every action value against the exact one, cell by cell: mean z^2 about 1.
    double z2 = 0;
    int cells = 0;
    for (size_t i = 0; i < ex.action_value_bb.size(); ++i) {
      if (s.action_value_se_bb[i] <= 1e-7) {
        CHECK_NEAR(s.action_value_bb[i], ex.action_value_bb[i], 1e-6);
        continue;
      }
      const double z = (s.action_value_bb[i] - ex.action_value_bb[i]) / s.action_value_se_bb[i];
      z2 += z * z;
      ++cells;
    }
    CHECK(cells > 300);
    CHECK(z2 / cells > 0.8 && z2 / cells < 1.2);
    // Reproducible at another thread count, bit for bit.
    so.pool = nullptr;
    const SampledResult s1 = evaluate_sampled(tree, *prof, so);
    CHECK(s1.seats[0].value_bb == s.seats[0].value_bb && s1.seats[1].gain_bb == s.seats[1].gain_bb);
    CHECK(s1.nash_conv_plugin_bb == s.nash_conv_plugin_bb);
    CHECK(s1.action_value_se_bb == s.action_value_se_bb && s1.nash_conv_ucb_bb == s.nash_conv_ucb_bb);
  }
}

TEST(pushfold_terminal_utility_multiway_matches_layered_pots) {
  // 5 and 6 seats, unequal stacks, antes: terminals with 4+ live hands and 4+ seat side pots, against an
  // independent pot layering, for random ranks with many ties.
  std::mt19937 rng(11);
  std::uniform_int_distribution<int> rk(1, 3);
  const std::vector<std::vector<double>> stacks = {{6, 9, 4, 12, 7}, {3, 8, 5, 5, 11, 2}, {7, 7, 7, 7, 7, 7}};
  for (const auto& st : stacks) {
    const int n = int(st.size());
    for (const double ante : {0.0, 0.125}) {
      const rules::PreflopTree tree = compile_or_throw(pushfold_spot(n, st, ante, 1000));
      const auto terms = terminal_infos(tree);
      int multiway = 0;
      for (const auto& t : terms) {
        multiway += t.showdown && std::popcount(uint32_t(t.live)) >= 4;
        for (int trial = 0; trial < 20; ++trial) {
          std::vector<uint16_t> ranks(static_cast<size_t>(n));
          for (auto& r : ranks) r = uint16_t(rk(rng));
          double sum = 0;
          for (int s = 0; s < n; ++s) {
            const double u = terminal_utility(t, s, ranks);
            CHECK_NEAR(u, layered_utility(tree, t.node, s, ranks), 1e-9);
            sum += u;
          }
          CHECK_NEAR(sum, 0.0, 1e-9);
        }
      }
      CHECK_EQ(multiway, n == 5 ? 6 : 22);  // every set of 4+ seats all-in: C(5, 4) + 1, C(6, 4) + 6 + 1
    }
  }
}

TEST(pushfold_sampled_multiway_matches_brute_force) {
  // 5 seats, unequal stacks and antes, a random profile that never folds or pushes for sure: the sampled
  // evaluator's values against a brute-force simulation that samples the actions and pays by
  // layered_utility (its own deals, its own pot code), within the two standard errors; zero-sum.
  gs::ThreadPoolOptions po;
  po.num_threads = 4;
  gs::ThreadPool pool(po);
  const std::vector<double> st{6, 9, 4, 12, 7};
  const rules::PreflopTree tree = compile_or_throw(pushfold_spot(5, st, 0.125, 1000));
  const int n = tree.seats();
  std::vector<double> prof = random_profile(tree, kClasses, 5);
  for (double& p : prof) p = 0.2 + 0.6 * p;  // rows of k = 2: still sum to 1
  SampledOptions so;
  so.select_deals = 1 << 14;
  so.evaluate_deals = 1 << 20;
  so.pool = &pool;
  const SampledResult s = evaluate_sampled(tree, prof, so);
  double sum = 0;
  for (const auto& x : s.seats) sum += x.value_bb;
  CHECK_NEAR(sum, 0.0, 1e-9);

  std::mt19937_64 rng(99);
  std::uniform_real_distribution<double> u01(0.0, 1.0);
  const int64_t deals = int64_t(1) << 20;
  std::vector<double> s1(size_t(n), 0.0), s2(size_t(n), 0.0);
  std::array<gs::Card, 52> deck;
  std::vector<int> cls(static_cast<size_t>(n));
  std::vector<uint16_t> ranks(static_cast<size_t>(n));
  const double bb = double(tree.spot().bb);
  for (int64_t d = 0; d < deals; ++d) {
    for (int i = 0; i < 52; ++i) deck[size_t(i)] = gs::Card(i);
    for (int i = 0; i < 2 * n + 5; ++i)
      std::swap(deck[size_t(i)], deck[size_t(i) + size_t(rng() % uint64_t(52 - i))]);
    for (int p = 0; p < n; ++p)
      cls[size_t(p)] = gs::hand_class_of(gs::Hole{deck[size_t(2 * p)], deck[size_t(2 * p + 1)]});
    int32_t id = 0;
    while (tree.node(id).kind == rules::NodeKind::kDecision) {
      const rules::Node& nd = tree.node(id);
      const auto edges = tree.edges(id);
      const double* row = prof.data() + size_t(tree.action_offset(nd.decision)) * kClasses +
                          size_t(cls[size_t(nd.actor)]) * edges.size();
      double x = u01(rng);
      size_t a = 0;
      while (a + 1 < edges.size() && x >= row[a]) x -= row[a++];
      id = edges[a].child;
    }
    if (tree.node(id).kind == rules::NodeKind::kShowdown) {
      const gs::BoardEval be(std::span<const gs::Card>(deck.data() + 2 * n, 5));
      for (int p = 0; p < n; ++p) ranks[size_t(p)] = be.rank(deck[size_t(2 * p)], deck[size_t(2 * p + 1)]);
    }
    for (int p = 0; p < n; ++p) {
      const double v = layered_utility(tree, id, p, ranks) / bb;
      s1[size_t(p)] += v;
      s2[size_t(p)] += v * v;
    }
  }
  for (int p = 0; p < n; ++p) {
    const double m = s1[size_t(p)] / double(deals);
    const double se = std::sqrt((s2[size_t(p)] / double(deals) - m * m) / double(deals));
    const auto& x = s.seats[size_t(p)];
    CHECK_NEAR(x.value_bb, m, 4 * std::sqrt(se * se + x.value_se_bb * x.value_se_bb));
    CHECK(std::isfinite(x.gain_ucb_bb) && x.gain_ucb_bb >= x.gain_bb);
  }
}

TEST(pushfold_pfref_round_trip) {
  const std::vector<double> st{10, 10};
  const rules::PreflopTree tree = compile_or_throw(pushfold_spot(2, st, 0.0));
  const ClassGame game(tree, hu_tables(), TerminalModel::kTrueGame);
  SolveOptions o;
  o.max_iterations = 500;
  const SolveResult r = solve(game, o);
  const Pfref f = make_pfref(tree, r.profile, r.eval, TerminalModel::kTrueGame, "hu_class.gseq=x",
                             "pushfold_exact test", "gpusolver");
  const std::string text = write_pfref(f);
  const Pfref g = parse_pfref(text);
  CHECK(write_pfref(g) == text);
  CHECK_EQ(g.seats, 2);
  CHECK(g.decisions.size() == 2 && g.decisions[1].actions.size() == 2);
  const rules::PreflopTree t2 = compile_or_throw(spot_of(g));
  CHECK_EQ(t2.size(), tree.size());
  const auto p2 = profile_of(g, t2);
  double maxd = 0;
  for (size_t i = 0; i < p2.size(); ++i) maxd = std::max(maxd, std::fabs(p2[i] - r.profile[i]));
  CHECK(maxd < 1e-8);
  const Evaluation e2 = evaluate_exact(game, p2);
  CHECK_NEAR(e2.nash_conv_bb, r.eval.nash_conv_bb, 1e-9);
  bool threw = false;
  try {
    parse_pfref("gs.pfref/1\nnonsense\n");
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(pushfold_refuses_what_it_cannot_solve) {
  bool threw = false;
  try {
    const std::vector<double> st{10, 10, 10, 10};
    const rules::PreflopTree t = compile_or_throw(pushfold_spot(4, st, 0.0));
    const ClassGame g(t, hu_tables(), TerminalModel::kTrueGame);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {  // three seats without three-way tables
    const std::vector<double> st{10, 10, 10};
    const rules::PreflopTree t = compile_or_throw(pushfold_spot(3, st, 0.0));
    const ClassGame g(t, hu_tables(), TerminalModel::kIndependentClasses);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {  // a tree with flop roots (the 100bb profile: opens and calls)
    rules::RulesSpot sp = pushfold_spot(2, std::vector<double>{100, 100}, 0.0);
    sp.preflop[0].allow = rules::kAllowFold | rules::kAllowCall | rules::kAllowCheck | rules::kAllowAllIn;
    const rules::PreflopTree t = compile_or_throw(sp);
    (void)terminal_infos(t);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// MC18: lock-aware best responses. No flags = the plain evaluation bit for bit; every infoset of a seat locked =
// no gain for that seat (bit for bit its value); heads-up, the small blind's one decision locked for some classes
// = the value of the profile in which the other classes play their best action; with three seats the locked best
// response lies between the value and the unlocked best response.
TEST(pushfold_locked_best_response) {
  const ClassTables tb = toy_tables();
  const int K = tb.classes;
  {
    const std::vector<double> st{3, 7};
    const rules::PreflopTree tree = compile_or_throw(pushfold_spot(2, st, 0.5));
    const ClassGame game(tree, tb, TerminalModel::kTrueGame);
    const std::vector<double> prof = random_profile(tree, K, 41);
    const auto& dec = tree.decision_nodes();
    const Evaluation plain = evaluate_exact(game, prof);
    std::vector<uint8_t> none(dec.size() * size_t(K), 0);
    const Evaluation zero = evaluate_exact(game, prof, nullptr, none);
    for (int s = 0; s < 2; ++s) CHECK(zero.best_response_bb[size_t(s)] == plain.best_response_bb[size_t(s)]);
    // The small blind (it acts first: decision 0) locked on classes 0 and 2.
    const int sb = tree.node(dec[0]).actor;
    std::vector<uint8_t> lk(dec.size() * size_t(K), 0);
    lk[0] = lk[2] = 1;
    const Evaluation e = evaluate_exact(game, prof, nullptr, lk);
    std::vector<double> best = prof;
    const size_t k = tree.node(dec[0]).num_edges;
    for (int c = 0; c < K; ++c) {
      if (lk[size_t(c)]) continue;
      size_t pick = 0;
      for (size_t a = 1; a < k; ++a)
        if (plain.action_value_bb[size_t(c) * k + a] > plain.action_value_bb[size_t(c) * k + pick]) pick = a;
      for (size_t a = 0; a < k; ++a) best[size_t(c) * k + a] = a == pick ? 1.0 : 0.0;
    }
    CHECK_NEAR(e.best_response_bb[size_t(sb)], evaluate_exact(game, best).value_bb[size_t(sb)], 1e-12);
    CHECK(e.gain_bb[size_t(sb)] > 0 && e.gain_bb[size_t(sb)] < plain.gain_bb[size_t(sb)]);
    CHECK(e.best_response_bb[size_t(1 - sb)] == plain.best_response_bb[size_t(1 - sb)]);
    // Every infoset of the small blind locked: no gain at all.
    std::fill(lk.begin(), lk.begin() + K, uint8_t(1));
    CHECK(evaluate_exact(game, prof, nullptr, lk).gain_bb[size_t(sb)] == 0.0);
  }
  {
    const std::vector<double> st{5, 8, 3};
    const rules::PreflopTree tree = compile_or_throw(pushfold_spot(3, st, 0.25));
    const ClassGame game(tree, tb, TerminalModel::kTrueGame);
    const std::vector<double> prof = random_profile(tree, K, 43);
    const auto& dec = tree.decision_nodes();
    const Evaluation plain = evaluate_exact(game, prof);
    std::vector<uint8_t> lk(dec.size() * size_t(K), 0);
    for (size_t i = 0; i < lk.size(); i += 3) lk[i] = 1;
    const Evaluation e = evaluate_exact(game, prof, nullptr, lk);
    for (int s = 0; s < 3; ++s) {
      CHECK(e.value_bb[size_t(s)] == plain.value_bb[size_t(s)]);
      CHECK(e.best_response_bb[size_t(s)] >= e.value_bb[size_t(s)] - 1e-12);
      CHECK(e.best_response_bb[size_t(s)] <= plain.best_response_bb[size_t(s)] + 1e-12);
    }
    CHECK(e.nash_conv_bb < plain.nash_conv_bb);
    std::vector<uint8_t> bad(3, 1);
    bool threw = false;
    try {
      (void)evaluate_exact(game, prof, nullptr, bad);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
}
