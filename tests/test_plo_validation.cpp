// PL4v (docs/design/pl4v.md): validation of the exact PLO engine at CI size. PV2a clairvoyance fixtures
// against their closed form (V1, V2), PV2b the sequence-form LP against the CFR engine (V3-V5), PV3 at CI
// size with the f64 reference evaluator, zero-sum and nuts-never-fold (V6), suit symmetry across solves (V7)
// and inside one solve (V8). The full-range runs (V10, V11) are bench/plo_validate's.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "plo_validation.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::plo_valid;

namespace {

TreeConfig pv_config(Street st, int pot, int stack, const char* bet, const char* raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s)
    c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

// n distinct random K-card hands not touching `dead`, weights in [0.05, 1] (or all 1).
HandSet random_hands(int k, CardMask dead, int n, std::mt19937_64& rng, bool unit_weights = false) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(all.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(all.size(), 1.0f);
  if (!unit_weights)
    for (float& x : w) x = u(rng);
  return make_hand_set(k, all, w);
}

// R plus its image under pi (weights carried over), so the set is closed under pi when pi is an involution.
HandSet closed_hands(int k, CardMask dead, int n, const SuitPerm& pi, std::mt19937_64& rng) {
  const HandSet r = random_hands(k, dead, n, rng);
  std::unordered_map<CardMask, std::pair<HoleCards, float>> m;
  for (int i = 0; i < r.size(); ++i) {
    const HoleCards& h = r.cards[size_t(i)];
    m.emplace(h.mask(), std::make_pair(h, r.weights[size_t(i)]));
    const HoleCards ph = permute(h, pi);
    m.emplace(ph.mask(), std::make_pair(ph, r.weights[size_t(i)]));
  }
  std::vector<HoleCards> hc;
  std::vector<float> w;
  for (const auto& [mask, hw] : m) {
    hc.push_back(hw.first);
    w.push_back(hw.second);
  }
  return make_hand_set(k, hc, w);
}

CardMask mask_of_board(const std::vector<Card>& b) { return mask_of(b); }

double pot_of(const OmahaSolver& s) { return s.tree().config().starting_pot; }

// Range-level frequency of `action` at a river-root decision node, reach-weighted by the hands' weights over
// the hands with sel[i] (all if sel is empty).
double range_freq(const OmahaSolver& s, uint32_t node, int action, const std::vector<uint8_t>& sel,
                  bool want) {
  const TreeNode& n = s.tree().node(node);
  const auto st = s.average_strategy(NodeRef{node, 0});
  const int nh = s.num_hands(n.player);
  double num = 0, den = 0;
  for (int i = 0; i < nh; ++i) {
    if (!sel.empty() && bool(sel[size_t(i)]) != want) continue;
    const double w = s.hands(n.player).weights[size_t(i)];
    num += w * st[size_t(action) * size_t(nh) + size_t(i)];
    den += w;
  }
  return num / den;
}

// The bettor's betting node and the caller's node facing the bet in a clairvoyance tree.
struct ClairvoyanceNodes {
  uint32_t bet_node = 0;
  int bet_action = -1;
  uint32_t call_node = 0;
  int call_action = -1;
};

ClairvoyanceNodes find_nodes(const ActionTree& t, int bettor) {
  ClairvoyanceNodes r;
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& nd = t.node(n);
    if (nd.kind != NodeKind::kDecision) continue;
    for (int a = 0; a < nd.num_children; ++a) {
      const ActionKind k = t.action(n, a).kind;
      if (nd.player == bettor && k == ActionKind::kBet) {
        r.bet_node = n;
        r.bet_action = a;
      }
      if (nd.player != bettor && k == ActionKind::kCall) {
        r.call_node = n;
        r.call_action = a;
      }
    }
  }
  return r;
}

struct ClairvoyanceCase {
  Variant var;
  int bettor, pct;
  double v;
};

std::vector<ClairvoyanceCase> clairvoyance_cases() {
  std::vector<ClairvoyanceCase> out;
  for (Variant var : {Variant::kPlo4, Variant::kPlo5})
    for (int bettor = 0; bettor < 2; ++bettor) {
      out.push_back({var, bettor, 100, 0.5});
      out.push_back({var, bettor, 50, 0.6});
      out.push_back({var, bettor, 100, 0.8});
    }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// PV2a: clairvoyance game
// ---------------------------------------------------------------------------

// V1: the closed-form profile loaded into the engine is an equilibrium to 1e-6 pot, with the closed-form
// values.
TEST(plo_valid_clairvoyance_closed_form) {
  for (const ClairvoyanceCase& cc : clairvoyance_cases()) {
    const Clairvoyance g = make_clairvoyance(cc.var, cc.bettor, cc.pct, cc.v);
    const ActionTree tree(g.cfg);
    OmahaSolver s(tree, g.board, g.hands, cc.var);
    load_closed_form(s, g);
    const double P = pot_of(s);
    const double expl = s.exploitability();
    const OmahaRootValues rv = s.root_values();
    const int X = g.bettor, Y = 1 - g.bettor;
    double worst = 0;
    for (int i = 0; i < s.num_hands(X); ++i)
      worst =
          std::max(worst, std::fabs(rv.ev[size_t(X)][size_t(i)] - (g.nut[size_t(i)] ? g.ev_nut : g.ev_air)));
    for (int j = 0; j < s.num_hands(Y); ++j)
      worst = std::max(worst, std::fabs(rv.ev[size_t(Y)][size_t(j)] - g.ev_caller));
    std::printf(
        "  %s bettor %d s=%.2f v=%.3f (%s, %d/%d hands): expl %.3g pot, value %.9f vs %.9f, per-hand max |d| "
        "%.3g pot\n",
        std::string(variant_name(cc.var)).c_str(), X, g.s, g.v, g.mixed ? "mixed" : "pure", s.num_hands(X),
        s.num_hands(Y), expl / P, rv.game_value[size_t(X)], g.value_bettor, worst / P);
    CHECK(std::fabs(expl) <= 1e-6 * P);
    CHECK(std::fabs(rv.game_value[size_t(X)] - g.value_bettor) <= 1e-6 * P);
    CHECK(std::fabs(rv.game_value[size_t(Y)] - (P - g.value_bettor)) <= 1e-6 * P);
    CHECK(worst <= 1e-6 * P);
  }
}

// V2: DCFR from scratch converges to the closed form (4,000 iterations: 0.004-0.010% pot when calibrated;
// DCFR's average restarts at powers of 4, so the curve is not monotone).
TEST(plo_valid_clairvoyance_cfr) {
  for (const ClairvoyanceCase& cc : clairvoyance_cases()) {
    const Clairvoyance g = make_clairvoyance(cc.var, cc.bettor, cc.pct, cc.v);
    const ActionTree tree(g.cfg);
    OmahaSolver s(tree, g.board, g.hands, cc.var);
    s.iterate(4000);
    const double P = pot_of(s);
    const double expl = s.exploitability_pct();
    const OmahaRootValues rv = s.root_values();
    const ClairvoyanceNodes nd = find_nodes(tree, g.bettor);
    const double bluff = range_freq(s, nd.bet_node, nd.bet_action, g.nut, false);
    const double value_bet = range_freq(s, nd.bet_node, nd.bet_action, g.nut, true);
    const double call = range_freq(s, nd.call_node, nd.call_action, {}, true);
    // Per-hand spread of the frequencies (strategically identical hands).
    double spread = 0;
    {
      const auto st = s.average_strategy(NodeRef{nd.bet_node, 0});
      const int nh = s.num_hands(g.bettor);
      for (int i = 0; i < nh; ++i)
        if (!g.nut[size_t(i)])
          spread = std::max(spread, std::fabs(st[size_t(nd.bet_action) * size_t(nh) + size_t(i)] - bluff));
    }
    std::printf(
        "  %s bettor %d s=%.2f v=%.3f: expl %.3g%% pot, bluff %.6f vs %.6f (spread %.2g), value bets %.6f, "
        "call %.6f vs %.6f, value %.6f vs %.6f\n",
        std::string(variant_name(cc.var)).c_str(), g.bettor, g.s, g.v, expl, bluff, g.bluff_freq, spread,
        value_bet, call, g.call_freq, rv.game_value[size_t(g.bettor)], g.value_bettor);
    CHECK(expl <= 0.02);
    CHECK(std::fabs(bluff - g.bluff_freq) <= 5e-3);
    CHECK(spread <= 1e-6);
    CHECK(std::fabs(call - g.call_freq) <= 5e-3);
    if (g.mixed) CHECK(value_bet >= 1 - 1e-4);
    CHECK(std::fabs(rv.game_value[size_t(g.bettor)] - g.value_bettor) <= 1e-4 * P);
  }
}

// ---------------------------------------------------------------------------
// PV2b: sequence-form LP
// ---------------------------------------------------------------------------

namespace {

struct LpCase {
  Variant var;
  const char* board;
  int hands;
  int stack;
  uint64_t seed;
  int shared = 0;  // player 1 holds this many of player 0's hands (identical hands: the same-hand term)
};

// n distinct hands: the first `shared` hands of `a` (new weights), the rest drawn at random.
HandSet overlapping_hands(const HandSet& a, int shared, CardMask dead, int n, std::mt19937_64& rng) {
  std::vector<HoleCards> hc(a.cards.begin(), a.cards.begin() + std::min(shared, a.size()));
  std::unordered_set<CardMask> seen;
  for (const HoleCards& h : hc) seen.insert(h.mask());
  const HandSet extra = random_hands(a.k, dead, n + a.size(), rng);
  for (int i = 0; i < extra.size() && int(hc.size()) < n; ++i)
    if (seen.insert(extra.masks[size_t(i)]).second) hc.push_back(extra.cards[size_t(i)]);
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(hc.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(a.k, hc, w);
}

void check_lp_case(const LpCase& lc, int iters) {
  const ActionTree tree(pv_config(Street::kRiver, 100, lc.stack, "50%,pot", "pot"));
  const auto board = *parse_cards(lc.board);
  const int k = hole_cards(lc.var);
  std::mt19937_64 rng(lc.seed);
  std::array<HandSet, 2> hs;
  hs[0] = random_hands(k, mask_of_board(board), lc.hands, rng);
  hs[1] = lc.shared > 0 ? overlapping_hands(hs[0], lc.shared, mask_of_board(board), lc.hands, rng)
                        : random_hands(k, mask_of_board(board), lc.hands, rng);
  int common = 0;
  for (const CardMask m : hs[1].masks) common += std::count(hs[0].masks.begin(), hs[0].masks.end(), m) > 0;
  CHECK(common >= lc.shared);
  OmahaSolver s(tree, board, hs, lc.var);
  const RiverLp lp = solve_river_lp(s);
  CHECK(lp.error.empty());
  if (!lp.error.empty()) {
    std::printf("  LP failed: %s\n", lp.error.c_str());
    return;
  }
  const double P = pot_of(s);
  // V3: the two LPs agree.
  CHECK(std::fabs(lp.value[0] + lp.value[1]) <= 1e-9 * P);
  // V4: the LP profile in the engine.
  load_profile(s, lp.strategy);
  const double expl_lp = s.exploitability();
  const auto cur_lp = s.current_values();
  CHECK(std::fabs(expl_lp) <= 1e-6 * P);
  CHECK(std::fabs(cur_lp[0] - lp.value[0]) <= 1e-6 * P);
  // V5: DCFR from scratch, compared with the LP value.
  OmahaSolver c(tree, board, hs, lc.var);
  c.iterate(iters);
  const auto br = c.best_response_values();
  const auto cur = c.current_values();
  const double expl = c.exploitability();
  CHECK(lp.value[0] <= br[0] + 1e-6 * P);
  CHECK(lp.value[0] >= -br[1] - 1e-6 * P);
  CHECK(std::fabs(cur[0] - lp.value[0]) <= 2 * expl + 1e-6 * P);
  CHECK(expl <= 1e-4 * P);
  std::printf(
      "  %s %s %dx%d (%d shared) stack %d (%zu nodes): LP %dx%d / %dx%d, %d+%d pivots, %.2f s; v0* %.9f "
      "(v0*+v1* %.2g); "
      "LP profile expl %.3g pot, cur0 - v0* %.3g; DCFR %d it: expl %.3g pot, bracket [%.9f, %.9f]\n",
      std::string(variant_name(lc.var)).c_str(), lc.board, s.num_hands(0), s.num_hands(1), common, lc.stack,
      tree.size(), lp.rows[0], lp.cols[0], lp.rows[1], lp.cols[1], lp.pivots[0], lp.pivots[1], lp.seconds,
      lp.value[0], lp.value[0] + lp.value[1], expl_lp / P, (cur_lp[0] - lp.value[0]) / P, iters, expl / P,
      -br[1], br[0]);
}

}  // namespace

TEST(plo_valid_lp_vs_cfr) {
  const LpCase cases[] = {
      {Variant::kPlo4, "Th8h4s3c2h", 12, 1000, 1},
      {Variant::kPlo4, "KsKd9c5h2s", 16, 400, 2},
      {Variant::kPlo4, "AhJh7h6c2d", 20, 300, 3},
      {Variant::kPlo5, "Qc9d6s4h3c", 12, 400, 4},
      {Variant::kNlhe, "Kh9h4c2d7h", 16, 1000, 5},
      // Hands held by both players (the fold terminals' identical-hand correction; at showdown they tie).
      {Variant::kPlo4, "Th8h4s3c2h", 16, 1000, 6, 16},
      {Variant::kPlo5, "Qc9d6s4h3c", 12, 400, 7, 8},
      {Variant::kNlhe, "Kh9h4c2d7h", 16, 1000, 8, 10},
  };
  for (const LpCase& lc : cases) check_lp_case(lc, 2000);
}

// The LP on the clairvoyance fixtures: its game value is the closed form (a check of the LP code that does
// not use the engine), and its profile has the closed-form range-level frequencies.
TEST(plo_valid_lp_clairvoyance) {
  for (const ClairvoyanceCase& cc : clairvoyance_cases()) {
    const Clairvoyance g = make_clairvoyance(cc.var, cc.bettor, cc.pct, cc.v);
    const ActionTree tree(g.cfg);
    OmahaSolver s(tree, g.board, g.hands, cc.var);
    const RiverLp lp = solve_river_lp(s);
    CHECK(lp.error.empty());
    if (!lp.error.empty()) continue;
    const double P = pot_of(s);
    const double share = lp.value[size_t(g.bettor)] + 0.5 * P;
    load_profile(s, lp.strategy);
    const ClairvoyanceNodes nd = find_nodes(tree, g.bettor);
    const double bluff = range_freq(s, nd.bet_node, nd.bet_action, g.nut, false);
    const double call = range_freq(s, nd.call_node, nd.call_action, {}, true);
    std::printf(
        "  LP %s bettor %d s=%.2f v=%.3f: value %.12f vs %.12f, bluff %.9f vs %.9f, call %.9f vs %.9f\n",
        std::string(variant_name(cc.var)).c_str(), g.bettor, g.s, g.v, share, g.value_bettor, bluff,
        g.bluff_freq, call, g.call_freq);
    CHECK(std::fabs(share - g.value_bettor) <= 1e-9 * P);
    if (g.mixed) {  // range-level frequencies are unique in the mixed regime
      CHECK(std::fabs(bluff - g.bluff_freq) <= 1e-6);
      CHECK(std::fabs(call - g.call_freq) <= 1e-6);
    }
  }
}

// The simplex on a textbook LP and a matrix game with a known value.
TEST(plo_valid_dense_lp) {
  // min -x - y  s.t. x + 2y + s1 = 4, 3x + y + s2 = 6 -> x = 1.6, y = 1.2, objective -2.8.
  DenseMatrix A(2, 4);
  A.at(0, 0) = 1, A.at(0, 1) = 2, A.at(0, 2) = 1;
  A.at(1, 0) = 3, A.at(1, 1) = 1, A.at(1, 3) = 1;
  const LpResult r = solve_lp(A, {4, 6}, {-1, -1, 0, 0}, {2, 3});
  CHECK(r.ok);
  CHECK(std::fabs(r.objective + 2.8) <= 1e-12);
  CHECK(std::fabs(r.z[0] - 1.6) <= 1e-12 && std::fabs(r.z[1] - 1.2) <= 1e-12);
  // Equality rows with artificials: min x + y s.t. x + y = 1, x - y = 0.5 -> objective 1.
  DenseMatrix B(2, 2);
  B.at(0, 0) = 1, B.at(0, 1) = 1, B.at(1, 0) = 1, B.at(1, 1) = -1;
  const LpResult q = solve_lp(B, {1, 0.5}, {1, 1}, {-1, -1});
  CHECK(q.ok && std::fabs(q.objective - 1) <= 1e-12 && std::fabs(q.z[0] - 0.75) <= 1e-12);
  // Infeasible: x + y = -1 with x, y >= 0.
  DenseMatrix C(1, 2);
  C.at(0, 0) = 1, C.at(0, 1) = 1;
  CHECK(!solve_lp(C, {-1}, {0, 0}, {-1}).ok);
}

// ---------------------------------------------------------------------------
// PV3 at CI size: f64 reference, zero-sum, nuts never fold
// ---------------------------------------------------------------------------

TEST(plo_valid_river_f64_reference) {
  const ActionTree tree(pv_config(Street::kRiver, 100, 1000, "50%,pot", "pot"));
  const auto board = *parse_cards("Th8h4s3c2h");
  std::mt19937_64 rng(7);
  std::array<HandSet, 2> hs = {random_hands(4, mask_of_board(board), 3000, rng),
                               random_hands(4, mask_of_board(board), 3000, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  s.iterate(300);
  const double P = pot_of(s);
  const double expl = s.exploitability_pct();
  const auto br = s.best_response_values();
  const auto cur = s.current_values();
  const OmahaRootValues rv = s.root_values();
  const F64Values f = f64_river_values(s);
  double ev_worst = 0;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < s.num_hands(p); ++i)
      ev_worst =
          std::max(ev_worst, std::fabs(double(rv.ev[size_t(p)][size_t(i)]) - f.ev[size_t(p)][size_t(i)]));
  std::printf(
      "  PLO4 river 3000x3000, 300 it: expl %.5f%% pot; f64 reference: br %.3g / %.3g, cur %.3g / %.3g pot, "
      "per-hand EV max |d| %.3g pot; zero-sum %.3g pot\n",
      expl, (br[0] - f.br[0]) / P, (br[1] - f.br[1]) / P, (cur[0] - f.cur[0]) / P, (cur[1] - f.cur[1]) / P,
      ev_worst / P, (cur[0] + cur[1]) / P);
  CHECK(expl <= 0.5);
  for (int p = 0; p < 2; ++p) {
    CHECK(std::fabs(br[p] - f.br[p]) <= 1e-7 * P);
    CHECK(std::fabs(cur[p] - f.cur[p]) <= 1e-7 * P);
  }
  CHECK(ev_worst <= 2e-6 * P);
  CHECK(std::fabs(cur[0] + cur[1]) <= 1e-6 * P);
  CHECK(std::fabs(f.cur[0] + f.cur[1]) <= 1e-9 * P);
  // Nuts never fold.
  double worst_fold = 0;
  int nut_nodes = 0;
  for (uint32_t n = 0; n < tree.size(); ++n) {
    const TreeNode& nd = tree.node(n);
    if (nd.kind != NodeKind::kDecision) continue;
    int fold = -1;
    for (int a = 0; a < nd.num_children; ++a)
      if (tree.action(n, a).kind == ActionKind::kFold) fold = a;
    if (fold < 0) continue;
    const auto nuts = nut_hands(s, nd.player, board);
    const auto st = s.average_strategy(NodeRef{n, 0});
    const int nh = s.num_hands(nd.player);
    for (int i : nuts) worst_fold = std::max(worst_fold, double(st[size_t(fold) * size_t(nh) + size_t(i)]));
    nut_nodes += nuts.empty() ? 0 : 1;
  }
  std::printf("  nuts never fold: %d nodes facing a bet, max nut fold frequency %.3g\n", nut_nodes,
              worst_fold);
  CHECK(nut_nodes > 0);
  CHECK(worst_fold <= 1e-5);
}

// ---------------------------------------------------------------------------
// Suit symmetry (pl4v.md §3.5)
// ---------------------------------------------------------------------------

namespace {

void check_cross_permutation(Street st, const char* board_text, int n, int iters, const SuitPerm& pi,
                             uint64_t seed, const char* bet, const char* raise, int stack) {
  const ActionTree tree(pv_config(st, 100, stack, bet, raise));
  const auto board = *parse_cards(board_text);
  std::mt19937_64 rng(seed);
  std::array<HandSet, 2> hs = {random_hands(4, mask_of_board(board), n, rng),
                               random_hands(4, mask_of_board(board), n, rng)};
  std::vector<Card> pboard;
  for (Card c : board) pboard.push_back(permute(c, pi));
  std::array<std::vector<int>, 2> to_new;
  std::array<HandSet, 2> ps = {permute(hs[0], pi, &to_new[0]), permute(hs[1], pi, &to_new[1])};
  OmahaSolver a(tree, board, hs, Variant::kPlo4), b(tree, pboard, ps, Variant::kPlo4);
  a.iterate(iters);
  const double P = pot_of(a);
  // (a) A's profile mapped into B: the same game, so the same values.
  map_profile(a, b, pi, to_new);
  const auto bra = a.best_response_values(), brb = b.best_response_values();
  const auto cua = a.current_values(), cub = b.current_values();
  const OmahaRootValues rva = a.root_values(), rvb = b.root_values();
  double ev_fixed = 0;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < a.num_hands(p); ++i)
      ev_fixed =
          std::max(ev_fixed, std::fabs(double(rva.ev[size_t(p)][size_t(i)]) -
                                       double(rvb.ev[size_t(p)][size_t(to_new[size_t(p)][size_t(i)])])));
  for (int p = 0; p < 2; ++p) {
    CHECK(std::fabs(bra[p] - brb[p]) <= 1e-6 * P);
    CHECK(std::fabs(cua[p] - cub[p]) <= 1e-6 * P);
  }
  CHECK(ev_fixed <= 2e-6 * P);
  // (b) B trained independently.
  OmahaSolver c(tree, pboard, ps, Variant::kPlo4);
  c.iterate(iters);
  const double ea = a.exploitability_pct(), ec = c.exploitability_pct();
  const OmahaRootValues rvc = c.root_values();
  double ev_trained = 0;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < a.num_hands(p); ++i)
      ev_trained =
          std::max(ev_trained, std::fabs(double(rva.ev[size_t(p)][size_t(i)]) -
                                         double(rvc.ev[size_t(p)][size_t(to_new[size_t(p)][size_t(i)])])));
  std::printf(
      "  %s %s -> permuted, %d hands, %d it: fixed profile br %.3g / %.3g, cur %.3g pot, per-hand EV %.3g "
      "pot; "
      "trained: expl %.8f%% vs %.8f%% pot, per-hand EV max |d| %.3g pot\n",
      st == Street::kRiver ? "river" : "turn", board_text, n, iters, (bra[0] - brb[0]) / P,
      (bra[1] - brb[1]) / P, (cua[0] - cub[0]) / P, ev_fixed / P, ea, ec, ev_trained / P);
  // Observed bitwise equal (the kernels' f64 sums of f32 terms are exact in any order); gated with a margin.
  CHECK(std::fabs(ea - ec) <= 1e-6 * ea + 1e-9);
  CHECK(ev_trained <= 1e-5 * P);
}

}  // namespace

// V7: a suit permutation of board and ranges.
TEST(plo_valid_suit_permutation_across_solves) {
  check_cross_permutation(Street::kRiver, "Th8h4s3c2h", 2000, 200, {2, 0, 3, 1}, 11, "50%,pot", "pot", 1000);
  check_cross_permutation(Street::kTurn, "Ac9d6h3h", 200, 100, {1, 2, 3, 0}, 12, "pot", "pot", 400);
}

namespace {

// V8 on one solve: hand h and sigma(h) at every decision instance (node, board) <-> (node, sigma(board)).
void check_self_symmetry(Street st, const char* board_text, int n, int iters, uint64_t seed, double strat_tol,
                         double ev_tol) {
  const SuitPerm sigma = {3, 1, 2, 0};  // c <-> s
  const ActionTree tree(pv_config(st, 100, 400, "pot", "pot"));
  const auto board = *parse_cards(board_text);
  for (Card c : board) CHECK(permute(c, sigma) == c);
  std::mt19937_64 rng(seed);
  std::array<HandSet, 2> hs = {closed_hands(4, mask_of_board(board), n, sigma, rng),
                               closed_hands(4, mask_of_board(board), n, sigma, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  s.iterate(iters);
  const double P = pot_of(s);
  std::array<std::vector<int>, 2> img = {hand_map(hs[0], sigma), hand_map(hs[1], sigma)};
  std::unordered_map<CardMask, int> river_index;
  for (int b = 0; b < s.num_boards(Street::kRiver); ++b) {
    const BoardInstance& bi = s.board(Street::kRiver, b);
    CardMask m = 0;
    for (int c = 0; c < bi.num_cards; ++c) m |= card_bit(bi.cards[size_t(c)]);
    river_index[m] = b;
  }
  double worst = 0;
  int pairs = 0;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& nd = tree.node(r.node);
    int rb = r.board;
    if (nd.street != tree.config().initial_street) {
      const BoardInstance& bi = s.board(nd.street, r.board);
      CardMask m = 0;
      for (int c = 0; c < bi.num_cards; ++c) m |= card_bit(permute(bi.cards[size_t(c)], sigma));
      rb = river_index.at(m);
    }
    const auto x = s.average_strategy(r), y = s.average_strategy(NodeRef{r.node, rb});
    const int nh = s.num_hands(nd.player);
    const CardMask bm = [&] {
      const BoardInstance& bi = s.board(nd.street, r.board);
      CardMask m = 0;
      for (int c = 0; c < bi.num_cards; ++c) m |= card_bit(bi.cards[size_t(c)]);
      return m;
    }();
    for (int i = 0; i < nh; ++i) {
      if (hs[nd.player].masks[size_t(i)] & bm) continue;
      const int j = img[nd.player][size_t(i)];
      CHECK(j >= 0);
      if (j < 0 || (j == i && rb == r.board)) continue;
      ++pairs;
      for (int a = 0; a < nd.num_children; ++a)
        worst = std::max(worst, double(std::fabs(x[size_t(a) * size_t(nh) + size_t(i)] -
                                                 y[size_t(a) * size_t(nh) + size_t(j)])));
    }
  }
  const OmahaRootValues rv = s.root_values();
  double ev_worst = 0;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < s.num_hands(p); ++i)
      ev_worst = std::max(ev_worst, std::fabs(double(rv.ev[size_t(p)][size_t(i)]) -
                                              double(rv.ev[size_t(p)][size_t(img[size_t(p)][size_t(i)])])));
  std::printf(
      "  self symmetry %s %s (%d / %d hands, %d it, expl %.4f%% pot): %d (hand, instance) pairs, strategy "
      "max |d| %.3g, root EV max |d| %.3g pot\n",
      st == Street::kRiver ? "river" : "turn", board_text, s.num_hands(0), s.num_hands(1), iters,
      s.exploitability_pct(), pairs, worst, ev_worst / P);
  CHECK(pairs > 0);
  CHECK(worst <= strat_tol);
  CHECK(ev_worst <= ev_tol * P);
}

}  // namespace

// V8: boards with two absent suits (clubs and spades) are invariant under swapping them.
TEST(plo_valid_suit_symmetry_within_solve) {
  // Observed bitwise equal; gated with a margin (strategy 1e-5, root EV 1e-6 pot).
  check_self_symmetry(Street::kRiver, "AhKh7h4d2d", 1500, 200, 21, 1e-5, 1e-6);
  check_self_symmetry(Street::kTurn, "AhKh7d2d", 150, 60, 22, 1e-5, 1e-6);
}
