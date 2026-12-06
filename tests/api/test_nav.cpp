// E3 navigation (contract C4, node_paths.md; C5 shapes, nodeview.md) on the real engine:
// - every C4 path vector (S3 QsJh2h two-tone, S3 QsJh2d rainbow) on the engine's own S3 tree: Pio id, resolved
//   path, suit permutation, node kind, Pio -> canonical round trip (tree-only navigator, no arena);
// - remapped strategies through isomorphic cards == a solve without isomorphism (display suits);
// - solver hand order -> 1326 scatter, reach products, root values == RootValues;
// - navigate == line + node; chance views; error codes and locations; fuzzed garbage never throws.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <set>
#include <sstream>

#include "../test_framework.hpp"
#include "engine_test_backend.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gsol/hu_spot.hpp"
#include "mini_json.hpp"
#include "nav/navigator.hpp"

using namespace gs;

namespace {

std::string read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
std::string src(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

// Tree-only navigator over a spot (paths, Pio ids, resolution; no solver).
struct TreeOnly {
  solfile::HuSpot sp;
  std::unique_ptr<ActionTree> tree;
  std::unique_ptr<nav::Navigator> nav;
  PrivateHands h0, h1;
  TreeOnly(const std::string& spot_json, bool iso) : sp(solfile::compile_hu_spot(spot_json)) {
    tree = std::make_unique<ActionTree>(sp.config);
    const CardMask bm = mask_of(sp.board);
    h0 = private_hands(sp.ranges[0], bm);
    h1 = private_hands(sp.ranges[1], bm);
    nav = std::make_unique<nav::Navigator>(*tree, sp.board, std::array<std::vector<Hole>, 2>{h0.hands, h1.hands},
                                           std::array<std::vector<float>, 2>{h0.weights, h1.weights}, iso, sp.meta);
  }
};

std::string perm_string(const std::array<uint8_t, 4>& p) {
  std::string s;
  for (uint8_t x : p) s.push_back("cdhs"[x]);
  return s;
}

void run_engine_vectors(const std::string& name) {
  TreeOnly t(read_file(src("schemas/examples/" + name + ".ispot")), true);
  const auto doc = gs::test::json::parse_file(src("tests/fixtures/path/" + name + ".json"));
  const auto& vs = doc["vectors"];
  size_t ok = 0, permuted = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    const auto& v = vs[i];
    api::Status st;
    auto w = t.nav->walk(v["display"].str, st);
    CHECK(w.has_value());
    if (!w) {
      std::fprintf(stderr, "  %s: %s (%s)\n", v["display"].str.c_str(), st.message.c_str(), st.location.c_str());
      continue;
    }
    const size_t n = w->steps.size();
    const NodeKind k = t.tree->node(w->nodes.back()).kind;
    // The vectors follow tree_info --dump, which prints an all-in runout chance node as a terminal (pfs keeps
    // the runout as one terminal); the engine tree and the navigator keep it a chance node.
    const bool runout = t.tree->node(w->nodes.back()).runout;
    const char kind = k == NodeKind::kDecision ? 'N' : (k == NodeKind::kChance && !runout) ? 'D' : 'T';
    const bool good = t.nav->display_path(*w, n) == v["display"].str && t.nav->pio_id(*w, n) == v["pio"].str &&
                      t.nav->resolved_path(*w, n) == v["resolved"].str && perm_string(w->perms.back()) == v["perm"].str &&
                      kind == v["kind"].str[0];
    if (!good)
      std::fprintf(stderr, "  %s: pio %s resolved %s perm %s\n", v["display"].str.c_str(), t.nav->pio_id(*w, n).c_str(),
                   t.nav->resolved_path(*w, n).c_str(), perm_string(w->perms.back()).c_str());
    CHECK(good);
    api::Status ps;
    CHECK(t.nav->canonical_path(v["pio"].str, ps) == v["display"].str);
    CHECK(ps.ok());
    const auto r = t.nav->resolve(v["display"].str);
    CHECK(r.status.ok() && r.resolved_path == v["resolved"].str);
    ok += good;
    permuted += v["perm"].str != "cdhs";
  }
  std::printf("  %s: %zu / %zu vectors on the engine tree (%zu permuted)\n", name.c_str(), ok, vs.size(), permuted);
  CHECK_EQ(ok, vs.size());
}

double max_diff(const std::vector<float>& a, const std::vector<float>& b, const std::vector<uint8_t>* mask = nullptr,
                size_t row_len = 0) {
  double m = 0;
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    if (mask && !(*mask)[i % row_len]) continue;
    m = std::max(m, double(std::fabs(a[i] - b[i])));
  }
  return m;
}

}  // namespace

TEST(api_nav_path_vectors_engine) {
  run_engine_vectors("S3_QsJh2h");
  run_engine_vectors("S3_QsJh2d");
}

TEST(api_nav_every_turn_river_resolves) {
  // Every live turn x river on the two-tone flop QsJh2h resolves to a board instance the engine's layout
  // instantiates (TreeLayout with the isomorphic provider, as the solvers build it; no arena).
  TreeOnly t(read_file(src("schemas/examples/S3_QsJh2h.ispot")), true);
  LayoutOptions lo;
  lo.use_isomorphism = true;
  lo.river_scratch = false;
  lo.terminal_lanes = 1;
  const TreeLayout L(*t.tree, t.sp.board, {t.h0.hands, t.h1.hands}, lo, isomorphic_outcomes, {t.h0.weights, t.h1.weights});
  std::set<std::pair<int, int>> inst;
  for (int b = 0; b < L.num_boards(Street::kRiver); ++b)
    inst.insert({L.board(Street::kRiver, b).cards[3], L.board(Street::kRiver, b).cards[4]});
  const CardMask bm = mask_of(t.sp.board);
  size_t pairs = 0, resolved_through = 0;
  for (int tc = 0; tc < kNumCards; ++tc) {
    if (bm & card_bit(Card(tc))) continue;
    for (int rc = 0; rc < kNumCards; ++rc) {
      if (rc == tc || (bm & card_bit(Card(rc)))) continue;
      const std::string p = "X/X/D" + card_string(Card(tc)) + "/X/X/D" + card_string(Card(rc));
      api::Status st;
      auto w = t.nav->walk(p, st);
      CHECK(w.has_value());
      if (!w) continue;
      const auto& sb = w->solved_boards.back();
      CHECK(inst.count({sb[3], sb[4]}) == 1);
      // The permutation maps the displayed cards onto the solved ones.
      CHECK(permute_suit(Card(rc), w->perms.back()) == sb[4]);
      ++pairs;
      resolved_through += sb[3] != tc || sb[4] != rc;
    }
  }
  std::printf("  %zu turn x river pairs resolve onto %zu instances (%zu through isomorphic cards)\n", pairs,
              inst.size(), resolved_through);
  CHECK_EQ(pairs, size_t(49 * 48));
}

TEST(api_nav_pio_and_links) {
  TreeOnly t(read_file(src("schemas/examples/S3_QsJh2h.ispot")), true);
  api::Status st;
  // node_paths.md §3 example: cumulative amounts (18 on the flop + 68 on the river = 86).
  CHECK(t.nav->to_pio("X/B18/C/D8d/X/X/D3d/X/B68", st) == "r:0:c:b18:c:8d:c:c:3d:c:b86");
  CHECK(st.ok());
  CHECK(t.nav->canonical_path("r:0:c:b18:c:8d:c:c:3d:c:b86", st) == "X/B18/C/D8d/X/X/D3d/X/B68");
  CHECK(t.nav->canonical_path("c:b18", st) == "X/B18");  // r:0 prefix optional
  CHECK(t.nav->canonical_path("r:0", st) == "-");
  CHECK(t.nav->canonical_path("-", st) == "-");
  CHECK(t.nav->canonical_path("BB:X/BTN:B18", st) == "X/B18");  // seat prefixes accepted, not emitted
  CHECK(st.ok());
  CHECK(t.nav->canonical_path("isolver://open?sol=01937a2b&path=X%2FB18%2FC%2FD8d&v=m%3Dev", st) == "X/B18/C/D8d");
  CHECK(st.ok());
  CHECK(t.nav->canonical_path("isolver://open?sol=x", st) == "-");

  // Header facts at the root and after a bet: amounts, labels, pot fractions, buckets.
  api::LineResult lr = t.nav->line("X/B18");
  CHECK(lr.status.ok());
  CHECK_EQ(lr.nodes.size(), size_t(3));
  const api::NodeHeader& root = lr.nodes[0];
  CHECK(root.path == "-" && root.pio_id == "r:0" && root.actor == 0 && root.pot == 55);
  CHECK(root.board.size() == 3 && root.taken == 0);
  CHECK(root.actions.size() == 2 && root.actions[1].token == "B18" && root.actions[1].pio_token == "b18");
  CHECK(root.actions[1].label == "Bet 18" && root.actions[1].bucket == api::SizeBucket::kSmall);
  CHECK_NEAR(root.actions[1].pot_fraction, 18.0 / 55, 1e-12);
  CHECK(root.stacks[0] == 975 && root.committed[0] == 28);  // 27.5 start.committed, rounded
  const api::NodeHeader& facing = lr.nodes[2];
  CHECK(facing.path == "X/B18" && facing.actor == 0 && facing.pot == 73 && facing.taken == -1);
  CHECK(facing.actions[0].token == "F" && facing.actions[1].token == "C" && facing.actions[1].street_to == 18);
  CHECK(facing.stacks[1] == 975 - 18);
  // A turn raise: raise-to / pot after calling.
  api::LineResult tr = t.nav->line("X/X/D8d/B41");
  CHECK(tr.status.ok());
  if (tr.status.ok()) {
    const auto& h = tr.nodes.back();
    bool saw_raise = false;
    for (const auto& a : h.actions)
      if (a.kind == api::ActionKind::kRaise) {
        saw_raise = true;
        CHECK(a.token == "R" + std::to_string(a.street_to));
        CHECK_NEAR(a.pot_fraction, double(a.street_to) / double(h.pot + 41), 1e-12);
        CHECK(a.pio_token == "b" + std::to_string(a.street_to));
      }
    CHECK(saw_raise);
    CHECK(tr.nodes[2].kind == api::NodeKind::kChance && tr.nodes[2].taken == -1);
  }
}

TEST(api_nav_errors) {
  TreeOnly t(read_file(src("schemas/examples/S3_QsJh2h.ispot")), true);
  struct Case {
    const char* path;
    api::Code code;
    const char* location;
  } cases[] = {
      {"X/B19", api::Code::kNotFound, "B19"},           // no such size
      {"X//C", api::Code::kInvalidArgument, "2"},       // empty step at offset 2
      {"X/B018", api::Code::kInvalidArgument, "B018"},  // leading zero
      {"X/X/DQs", api::Code::kNotFound, "DQs"},         // dead card
      {"X/X/D8D", api::Code::kInvalidArgument, "D8D"},  // suits are lower case
      {"X/X/X", api::Code::kNotFound, "X"},             // action at a chance node
      {"X/X/D8d8c", api::Code::kNotFound, "D8d8c"},     // one card per chance node
      {"X/B18/F/X", api::Code::kNotFound, "X"},         // past a terminal
      {"BTN:X", api::Code::kInvalidArgument, "BTN:X"},  // wrong seat
      {"r:0:c:b19", api::Code::kNotFound, "b19"},
      {"r:1:c", api::Code::kInvalidArgument, "r:1"},
  };
  for (const Case& c : cases) {
    api::Status st;
    CHECK(t.nav->canonical_path(c.path, st).empty());
    if (st.code != c.code || st.location != c.location)
      std::fprintf(stderr, "  %s -> code %d location '%s' (%s)\n", c.path, int(st.code), st.location.c_str(),
                   st.message.c_str());
    CHECK(st.code == c.code);
    CHECK(st.location == c.location);
  }
  CHECK(t.nav->chance("X").status.code == api::Code::kInvalidArgument);
  // Fuzz: garbage never throws, always a non-ok status or a valid path.
  std::mt19937 rng(7);
  const std::string alphabet = "XCFBRAD0123456789/:-rcfbsdhTJQKAx%? ";
  for (int i = 0; i < 20000; ++i) {
    std::string p;
    const int n = int(rng() % 24);
    for (int j = 0; j < n; ++j) p.push_back(alphabet[rng() % alphabet.size()]);
    api::Status st;
    try {
      const std::string c = t.nav->canonical_path(p, st);
      if (st.ok()) {
        api::Status st2;
        CHECK(t.nav->canonical_path(c, st2) == c);
      }
    } catch (...) {
      CHECK(false);
    }
  }
}

TEST(api_nav_iso_matches_plain_solve) {
  // The remapping through isomorphic cards, checked against a solver without isomorphism: every decision
  // instance of the plain solver (all 48 rivers) is navigated on the iso solve by its display path, the
  // display-suit strategy is written into the plain solver's hand order, and the plain solver then evaluates
  // to the same exploitability and root values as the iso solve. A wrong suit or hand permutation changes the
  // profile and the values. (Separate iso / plain solves are not compared iterate by iterate: regret matching is
  // discontinuous at zero regret and rounding differences flip strategies, test_solver_ref.cpp.)
  test::DirectSolve iso(test::kTurnSpotJson, true, 300), plain(test::kTurnSpotJson, false, 0);
  nav::Navigator ni(*iso.solver, iso.spot.board, true, iso.spot.meta);
  CHECK(iso.solver->layout().num_boards(Street::kRiver) < plain.solver->layout().num_boards(Street::kRiver));
  size_t instances = 0, permuted = 0;
  std::vector<float> buf;
  for (const NodeRef r : plain.solver->decision_instances()) {
    api::NodeQuery q;
    q.path = plain.solver->path(r);
    q.fields = api::kStrategy;
    q.with_line = false;
    const api::NavResult nav = ni.navigate(q, 300);
    CHECK(nav.status.ok());
    if (!nav.status.ok()) {
      std::fprintf(stderr, "  %s: %s\n", q.path.c_str(), nav.status.message.c_str());
      continue;
    }
    ++instances;
    permuted += nav.node.resolved_path != nav.node.header.path;
    const TreeNode& n = plain.solver->tree().node(r.node);
    const int nh = plain.solver->num_hands(n.player), k = n.num_children;
    CHECK_EQ(int(nav.node.header.actions.size()), k);
    buf.assign(size_t(k) * size_t(nh), 0.f);
    for (int h = 0; h < nh; ++h) {
      const int c = combo_index(plain.solver->hands(n.player)[size_t(h)]);
      for (int a = 0; a < k; ++a) buf[size_t(a) * nh + size_t(h)] = nav.node.strategy[size_t(a) * kNumCombos + size_t(c)];
    }
    plain.solver->set_average_strategy(r, buf.data());
  }
  const double pot = 100, ei = iso.solver->exploitability(), ep = plain.solver->exploitability();
  const RootValues ri = iso.solver->root_values(), rp = plain.solver->root_values();
  std::printf("  %zu plain instances (%zu through isomorphic cards): exploitability iso %.7f vs remapped plain %.7f\n",
              instances, permuted, ei, ep);
  CHECK_EQ(instances, plain.solver->decision_instances().size());
  CHECK(permuted > instances / 5);
  CHECK(ei > 0);
  CHECK_NEAR(ei, ep, 1e-6 * pot);
  for (int p = 0; p < 2; ++p) {
    CHECK_NEAR(ri.game_value[p], rp.game_value[p], 1e-6 * pot);
    CHECK(max_diff(ri.ev[p], rp.ev[p]) < 1e-4 * pot);
  }
  // Same check through the plain navigator: navigating the remapped plain solve gives back the iso data.
  nav::Navigator np(*plain.solver, plain.spot.board, false, plain.spot.meta);
  double worst = 0;
  for (const char* p : {"X/X/D3d", "X/X/DAd/X", "X/B50/C/DKd", "X/X/DTd/X/B75/R225"}) {
    api::NodeQuery q;
    q.path = p;
    q.fields = api::kStrategy | api::kReach;
    const api::NavResult a = ni.navigate(q, 300), b = np.navigate(q, 0);
    CHECK(a.status.ok() && b.status.ok() && a.node.present == b.node.present);
    CHECK(b.node.resolved_path == p && a.node.resolved_path != p);
    worst = std::max({worst, max_diff(a.node.strategy, b.node.strategy), max_diff(a.node.reach, b.node.reach)});
  }
  CHECK(worst < 1e-6);
}

TEST(api_nav_scatter_values_and_navigate) {
  test::DirectSolve s(test::kTurnSpotJson, true, 200);
  nav::Navigator nv(*s.solver, s.spot.board, true, s.spot.meta);
  nav::RootValueSource vals(*s.solver);
  vals.refresh();
  nv.set_value_source(&vals);

  // Root: 1326 scatter of the strategy and the initial weights, hand by hand.
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity;
  const api::NodeView v = nv.node(q, 200);
  CHECK(v.status.ok());
  const auto st = s.solver->average_strategy(NodeRef{0, 0});
  const int nh = s.solver->num_hands(0), k = int(v.header.actions.size());
  for (int h = 0; h < nh; ++h) {
    const int c = combo_index(s.solver->hands(0)[size_t(h)]);
    CHECK(v.present[size_t(c)] == 1);
    CHECK(v.reach[size_t(c)] == s.solver->initial_weights(0)[size_t(h)]);
    for (int a = 0; a < k; ++a) CHECK(v.strategy[size_t(a) * kNumCombos + size_t(c)] == st[size_t(a) * nh + size_t(h)]);
  }
  int present = 0;
  for (int c = 0; c < kNumCombos; ++c) present += v.present[size_t(c)];
  CHECK_EQ(present, nh);
  // Root values: seat EVs equal RootValues.game_value and sum to the pot (nodeview.md §5).
  const RootValues rv = s.solver->root_values();
  CHECK_EQ(v.seat_ev.size(), size_t(2));
  CHECK_NEAR(v.seat_ev[0], rv.game_value[0], 1e-3);
  CHECK_NEAR(v.seat_ev[1], rv.game_value[1], 1e-3);
  CHECK_NEAR(v.seat_ev[0] + v.seat_ev[1], 100.0, 1e-3);
  CHECK(!v.ev.empty() && !v.equity.empty() && !v.eqr.empty());
  CHECK(v.values_iteration == 200 && !v.values_stale);
  double fsum = 0;
  for (double f : v.action_freq) fsum += f;
  CHECK_NEAR(fsum, 1.0, 1e-6);
  CHECK(v.header.action_freq == v.action_freq);

  // Reach after OOP checks = initial weight x check probability; IP unchanged.
  q.path = "X";
  const api::NodeView vx = nv.node(q, 200);
  for (int h = 0; h < nh; ++h) {
    const int c = combo_index(s.solver->hands(0)[size_t(h)]);
    CHECK_NEAR(vx.reach[size_t(c)], s.solver->initial_weights(0)[size_t(h)] * st[size_t(h)], 1e-7);
  }
  CHECK(vx.ev.empty());  // v0.1: inner-node values come with E2's value pass
  CHECK(vx.seat_ev.empty());

  // navigate == line + node, on a path through an isomorphic card.
  for (const char* p : {"-", "X", "X/X/D3d", "X/B50/C/DKd/X", "X/B50/C/D9d/X/B150", "X/B50/F", "X/X"}) {
    api::NodeQuery nq;
    nq.path = p;
    nq.fields = api::kStrategy | api::kReach;
    const api::NavResult nav = nv.navigate(nq, 200);
    const api::LineResult ln = nv.line(p);
    const api::NodeView nd = nv.node(nq, 200);
    CHECK(nav.status.ok() && ln.status.ok() && nd.status.ok());
    CHECK_EQ(nav.line.size(), ln.nodes.size());
    for (size_t i = 0; i < ln.nodes.size() && i < nav.line.size(); ++i) {
      CHECK(nav.line[i].path == ln.nodes[i].path && nav.line[i].pio_id == ln.nodes[i].pio_id);
      CHECK(nav.line[i].action_freq == ln.nodes[i].action_freq && nav.line[i].taken == ln.nodes[i].taken);
    }
    CHECK(nav.node.strategy == nd.strategy && nav.node.reach == nd.reach && nav.node.present == nd.present);
    CHECK(nav.node.resolved_path == nd.resolved_path && nav.node.header.path == nd.header.path);
    // The last line header is the node's header (frequencies included).
    if (!nav.line.empty()) CHECK(nav.line.back().action_freq == nd.header.action_freq);
  }

  // Chance view: 52 cards, dead = board, clubs/diamonds resolve to clubs.
  const api::ChanceView cv = nv.chance("X/X");
  CHECK(cv.status.ok() && cv.cards.size() == 52 && cv.street == api::Street::kRiver);
  int dead = 0, isomorphic = 0;
  for (const auto& c : cv.cards) {
    dead += c.state == api::CardState::kDead;
    if (c.state == api::CardState::kIsomorphic) {
      ++isomorphic;
      CHECK(suit_of(Card(c.card)) == 1 && c.representative == c.card - 1);  // Xd -> Xc
    }
  }
  CHECK_EQ(dead, 4);
  CHECK_EQ(isomorphic, 13);
}

TEST(api_hand_classes_public) {
  CHECK(hand_class_name(0) == "AA" && hand_class_name(1) == "AKs" && hand_class_name(13) == "AKo");
  CHECK(hand_class_name(168) == "22" && hand_class_name(167) == "32o" && hand_class_name(12) == "A2s");
  int total = 0;
  for (int c = 0; c < kNumHandClasses; ++c) {
    std::array<int, 12> combos{};
    const int n = hand_class_combos(c, combos);
    CHECK_EQ(n, hand_class_size(c));
    total += n;
    for (int i = 0; i < n; ++i) CHECK_EQ(int(kComboClass[size_t(combos[size_t(i)])]), c);
  }
  CHECK_EQ(total, kNumCombos);
}
