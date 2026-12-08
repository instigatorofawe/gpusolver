// MC10: blueprints with an abstracted heads-up postflop (docs/design/mc10.md): tree parity with the exact
// engine (V3's precondition), postflop terminal payoffs equal to gs::settle_pots, card buckets, negative-regret
// pruning, gs.sol/2 nlhe_blueprint saves that reopen and browse postflop nodes, continuation, and the spot
// checks of tree.postflop entries.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <thread>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;

namespace {

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

const fs::path kExamples = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2";

json preflop_rules() { return read_json(kExamples / "6max_100bb.ispot")["spot"]["tree"]["preflop"]; }
json config_b() { return read_json(kExamples / "hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"]; }

// A small postflop tree (one size per street, one raise) for fast tests.
json small_postflop() {
  json e = config_b();
  json& sz = e[0]["tree"]["sizes"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : sz[st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e[0]["tree"]["raise_cap"] = {1, 1, 1};
  return e;
}

// seats 2: [BB, SB]; 3: [SB, BB, BTN]; 6: the 6-max seats. Stacks in bb.
json make_spot(int seats, double stack_bb, const json& postflop, bool antes = false, bool rake = false) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  if (antes) s["game"]["ante"] = {{"mode", "each"}, {"amount", 10}};
  if (rake) s["game"]["rake"] = {{"pct", 5}, {"cap", 60}, {"no_flop_no_drop", true}};
  const std::vector<std::string> ids = seats == 2   ? std::vector<std::string>{"BB", "SB"}
                                       : seats == 3 ? std::vector<std::string>{"SB", "BB", "BTN"}
                                                    : std::vector<std::string>{"SB", "BB", "UTG", "HJ", "CO", "BTN"};
  s["seats"] = json::array();
  for (const auto& id : ids) s["seats"].push_back({{"id", id}, {"stack", int(stack_bb * 100)}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"}, {"max_postflop_players", 2}, {"preflop", preflop_rules()}, {"postflop", postflop}};
  return s;
}

struct Built {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
};
Built build(const json& spot) {
  Built b;
  const gs::spot::CheckResult r = gs::spot::check_preflop(spot.dump());
  if (const auto* e = r.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
  b.normalized = r.normalized_json;
  rules::CompileResult cr = rules::compile_json(b.normalized);
  if (!cr.ok) throw std::runtime_error("compile");
  b.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  b.bp = std::make_shared<const nlhe::Blueprint>(*b.tree, b.normalized);
  return b;
}

// A tree's shape for comparisons: path -> kind | pot | actions, for every node.
std::string tree_signature(const gs::ActionTree& at) {
  const gs::TreeSummary m = gs::describe_tree(at);
  std::map<std::string, std::string> x;
  for (const auto& n : m.nodes) {
    std::string a;
    for (const auto& q : n.actions) a += gs::to_string(q) + ",";
    x[n.path] = std::to_string(int(n.kind)) + "|" + std::to_string(n.pot) + "|" + a;
  }
  std::string s;
  for (const auto& [k, v] : x) s += k + "=" + v + ";";
  return s;
}

std::string tokens(const gs::api::ActionVec& a) {
  std::string s;
  for (const auto& x : a) s += x.token + ",";
  return s;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Tree parity (V3's precondition): every postflop subtree of a blueprint is the tree the exact heads-up engine
// builds for the root's projected spot (api::describe_tree of that spot, node for node: path, kind, pot,
// actions), and the projection carries the line's pot, effective stack and seats.

TEST(mc10_tree_parity_hu_and_6max) {
  for (int seats : {2, 6}) {
    const Built b = build(make_spot(seats, 100, config_b()));
    CHECK(!b.bp->empty());
    std::set<int> templates_seen;
    for (int r = 0; r < int(b.bp->roots().size()); ++r) {
      const nlhe::PostflopRoot& root = b.bp->root(r);
      // The projection: two live seats, OOP first, effective stack, pot and commitments of the line.
      const json proj = json::parse(b.bp->root_spot(r, "QsJh2h"));
      CHECK(proj["seats"].size() == 2);
      CHECK(proj["start"]["pot"].get<int64_t>() == root.pot);
      CHECK(proj["seats"][0]["stack"].get<int64_t>() == root.eff && proj["seats"][1]["stack"].get<int64_t>() == root.eff);
      CHECK(proj["seats"][0]["id"] == b.tree->spot().ids[root.oop]);
      CHECK(proj["seats"][1]["id"] == b.tree->spot().ids[root.ip]);
      CHECK(root.oop < root.ip);
      templates_seen.insert(root.tmpl);  // every root (a shared template is checked once per root: cheap)
      const gs::api::TreeDescription d = gs::api::describe_tree(proj.dump(), "-", -1);
      CHECK(d.status.ok());
      const gs::ActionTree& at = b.bp->tree_of(r);
      const gs::TreeSummary mine = gs::describe_tree(at);
      CHECK(int64_t(at.size()) == d.total_nodes);
      CHECK(int64_t(d.outline.nodes.size()) == d.total_nodes);
      std::map<std::string, std::string> theirs;
      for (const auto& n : d.outline.nodes)
        theirs[n.path] = std::to_string(int(n.kind)) + "|" + std::to_string(n.pot) + "|" + tokens(n.actions);
      CHECK(theirs.size() == at.size());
      size_t same = 0;
      for (const auto& n : mine.nodes) {
        std::string acts;
        for (const auto& a : n.actions) acts += gs::to_string(a) + ",";
        const int kind = n.kind == gs::NodeKind::kDecision ? 0
                         : n.kind == gs::NodeKind::kChance ? 1
                         : n.kind == gs::NodeKind::kFold   ? 2
                                                           : 3;
        auto it = theirs.find(n.path);
        if (it != theirs.end() && it->second == std::to_string(kind) + "|" + std::to_string(n.pot) + "|" + acts) ++same;
      }
      CHECK(same == at.size());
    }
    CHECK(int(templates_seen.size()) == b.bp->num_templates());
  }
}

// Not circular: heads-up spots written by hand from the preflop line (pot, stack behind and committed chips
// worked out from the 6-max example's rules, without postflop_root_spot) build the same tree as the root's
// template, one per pot type, plus a 6-max line with a folded blind's dead chips in the pot.
TEST(mc10_tree_parity_hand_written) {
  struct Line {
    int seats;
    std::string path;  // the preflop line to the flop root
    std::string oop, ip;
    int64_t pot, committed, behind;
  };
  const std::vector<Line> lines = {
      {2, "C/X", "BB", "SB", 200, 100, 9900},                      // limped: SB completes, BB checks
      {2, "R300/C", "BB", "SB", 600, 300, 9700},                   // single raised: SB opens 3 bb, BB calls
      {2, "C/R400/C", "BB", "SB", 800, 400, 9600},                 // BB raises the limp 4x, SB calls
      {2, "R300/R1200/C", "BB", "SB", 2400, 1200, 8800},           // 3-bet pot: BB 4x, SB calls
      {2, "R300/R1200/R2640/C", "BB", "SB", 5280, 2640, 7360},     // 4-bet pot: SB 2.2x, BB calls
      {6, "F/F/F/R250/F/C", "BB", "BTN", 550, 250, 9750},          // BTN opens 2.5 bb, SB folds (50 dead), BB calls
  };
  std::map<int, Built> built;
  for (int seats : {2, 6}) built.emplace(seats, build(make_spot(seats, 100, config_b())));
  for (const Line& l : lines) {
    const Built& b = built.at(l.seats);
    int found = -1;
    for (int r = 0; r < int(b.bp->roots().size()); ++r)
      if (b.tree->path(b.bp->root(r).pre) == l.path) found = r;
    if (found < 0) std::printf("  no flop root at %s\n", l.path.c_str());
    CHECK(found >= 0);
    if (found < 0) continue;
    json s;
    s["schema"] = "gs.spot/2";
    s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
    s["seats"] = json::array();
    for (const std::string& id : {l.oop, l.ip})
      s["seats"].push_back({{"id", id}, {"stack", l.behind}, {"committed", l.committed}, {"range", gs::spot::kFullRangeText}});
    s["start"] = {{"street", "flop"}, {"board", "KdTc4s"}, {"pot", l.pot}};
    s["tree"] = config_b()[0]["tree"];
    const gs::ActionTree hand(gs::spot::compile(s.dump()).tree);
    const bool same = tree_signature(hand) == tree_signature(b.bp->tree_of(found));
    if (!same) std::printf("  %s: hand-written tree differs from the template\n", l.path.c_str());
    CHECK(same);
  }
}

// Node numbering: preflop ids first, then each root's template in ActionTree id order; locate() inverts it.
TEST(mc10_blueprint_numbering) {
  const Built b = build(make_spot(6, 100, small_postflop()));
  uint32_t next = b.bp->preflop_nodes();
  for (int r = 0; r < int(b.bp->roots().size()); ++r) {
    CHECK(b.bp->root(r).first == next);
    CHECK(b.bp->root_of_pre(b.bp->root(r).pre) == r);
    const uint32_t n = uint32_t(b.bp->tree_of(r).size());
    for (uint32_t i : {0u, n / 2, n - 1}) {
      const auto [rr, node] = b.bp->locate(next + i);
      CHECK(rr == r && node == i);
    }
    next += n;
  }
  CHECK(next == b.bp->total_nodes());
  CHECK(b.bp->locate(0).first == -1);
}

// ---------------------------------------------------------------------------------------------------------
// Buckets

TEST(mc10_synthetic_buckets) {
  std::array<uint32_t, 3> c{};
  CHECK(nlhe::Bucketing::parse_synthetic("synthetic:mod:8,9,10", c) && c == (std::array<uint32_t, 3>{8, 9, 10}));
  CHECK(!nlhe::Bucketing::parse_synthetic("synthetic:mod:8,9", c));
  CHECK(!nlhe::Bucketing::parse_synthetic("synthetic:mod:08,9,10", c));
  CHECK(!nlhe::Bucketing::parse_synthetic("sha256:00", c));
  const nlhe::Bucketing b = nlhe::Bucketing::load("synthetic:mod:8,9,10");
  CHECK(b.is_synthetic() && b.buckets(0) == 8 && b.buckets(2) == 10);
  const std::vector<gs::Card> board = *gs::parse_cards("QsJh2hAc5d");
  std::vector<uint16_t> out(gs::kNumCombos);
  b.board_buckets(std::span<const gs::Card>(board.data(), 4), out);
  int dead = 0;
  for (int ci = 0; ci < gs::kNumCombos; ++ci) {
    const gs::Hole h = gs::combo_hole(ci);
    const bool on = gs::mask_of({board.begin(), board.begin() + 4}) & h.mask();
    if (on) {
      ++dead;
      CHECK(out[size_t(ci)] == gs::cardabs::kNoBucket);
    } else {
      CHECK(out[size_t(ci)] < 9 && out[size_t(ci)] == b.bucket(1, h, board.data()));
    }
  }
  CHECK(dead == gs::kNumCombos - 1128);
  // Suit isomorphism: swapping two suits everywhere keeps the bucket.
  auto swap_hs = [](gs::Card x) {
    const int s = gs::suit_of(x);
    return gs::make_card(gs::rank_of(x), s == 2 ? 3 : s == 3 ? 2 : s);
  };
  std::vector<gs::Card> b2;
  for (gs::Card x : board) b2.push_back(swap_hs(x));
  const gs::Hole h{gs::make_card(12, 3), gs::make_card(11, 2)};
  CHECK(b.bucket(2, h, board.data()) == b.bucket(2, gs::Hole{swap_hs(h.c1), swap_hs(h.c2)}, b2.data()));
  bool threw = false;
  try {
    (void)nlhe::Bucketing::load("sha256:" + std::string(64, 'e'), "", fs::temp_directory_path() / "no_such_dir_mc10");
  } catch (const std::runtime_error& e) {
    threw = std::string(e.what()).find("abstraction file not found") != std::string::npos;
  }
  CHECK(threw);
}

// ---------------------------------------------------------------------------------------------------------
// Payoffs: every postflop terminal of a three-handed blueprint with antes and rake (5%, cap 0.6 bb) pays what
// gs::settle_pots pays on the dealt cards (folded seats' chips and antes in the pot, uncalled chips returned,
// splits and odd chips, rake), for every seat.

TEST(mc10_postflop_payoffs_equal_settle_pots) {
  for (const bool rake : {false, true}) {
    const Built b = build(make_spot(3, 30, small_postflop(), /*antes=*/true, rake));
    nlhe::GameSettings gs_;
    gs_.blueprint = b.bp;
    gs_.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
    if (rake) {
      gs_.rake.rate = 0.05;
      gs_.rake.cap = 60;
    }
    const nlhe::PreflopGame g(*b.tree, gs_);
    const gs::mccfr::PublicTree& pt = g.tree();
    const int n = g.num_players();
    const auto dead = b.tree->dead();
    int checked = 0, splits = 0;
    nlhe::PreflopGame::Deal d{};
    for (uint32_t node = g.preflop_nodes(); node < pt.size(); ++node) {
      if (pt.nodes[node].kind != gs::mccfr::NodeKind::kTerminal) continue;
      const auto [r, tnode] = b.bp->locate(node);
      const nlhe::PostflopRoot& root = b.bp->root(r);
      const gs::TreeNode& tn = b.bp->tree_of(r).node(tnode);
      for (int k = 0; k < 6; ++k) {
        gs::mccfr::RngStream rng(17, node, uint32_t(k), gs::mccfr::RngPurpose::kTraversal);
        g.deal(rng, d);
        if (k == 5) {  // a split: both live seats play the board (a royal flush on board)
          const std::vector<gs::Card> royal = *gs::parse_cards("AsKsQsJsTs");
          std::copy(royal.begin(), royal.end(), d.board.begin());
          gs::CardMask used = gs::mask_of(royal);
          int c = 0;
          for (int s = 0; s < n; ++s) {
            gs::Card h[2];
            for (int j = 0; j < 2; ++j) {
              while (used >> c & 1) ++c;
              h[j] = gs::Card(c);
              used |= gs::card_bit(gs::Card(c));
            }
            d.hole[size_t(s)] = gs::Hole{h[0], h[1]};
          }
          d.ranked = 0;
          d.board_ready = false;
          d.bucketed = 0;
        }
        gs::PotInput in;
        in.num_seats = n;
        in.saw_flop = true;
        in.players_saw_flop = 2;
        in.odd_chip_unit = 1;
        std::array<gs::HandRank, gs::kMaxSeats> ranks{};
        for (int s = 0; s < n; ++s) {
          in.dead[size_t(s)] = dead[size_t(s)];
          in.committed[size_t(s)] = gs::Chips(std::llround(g.paid_at(node, s))) - dead[size_t(s)];
          const bool live = s == root.oop || s == root.ip;
          const bool folded_post = tn.kind == gs::NodeKind::kFold && s == (tn.player == 0 ? root.oop : root.ip);
          if (!live || folded_post) in.folded |= 1u << s;
          std::array<gs::Card, 7> cards{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2};
          std::copy(d.board.begin(), d.board.end(), cards.begin() + 2);
          ranks[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(cards.data(), 7));
        }
        const gs::Settlement st = gs::settle_pots(in, std::span<const gs::HandRank>(ranks.data(), size_t(n)), gs_.rake);
        if (tn.kind == gs::NodeKind::kShowdown && ranks[root.oop] == ranks[root.ip]) ++splits;
        for (int s = 0; s < n; ++s) {
          const double u = g.utility(node, s, d);
          if (std::abs(u - st.net[size_t(s)]) > 1e-9) {
            std::fprintf(stderr, "node %u seat %d: utility %.6f, settle_pots %.6f\n", node, s, u, st.net[size_t(s)]);
            CHECK(false);
          }
        }
        ++checked;
      }
    }
    CHECK(checked > 1000);
    CHECK(splits > 50);
  }
}

// deal_fixed: the given board cards stay, nobody holds them, everything else is dealt.
TEST(mc10_deal_fixed_board) {
  const Built b = build(make_spot(3, 30, small_postflop()));
  nlhe::GameSettings s;
  s.blueprint = b.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
  const nlhe::PreflopGame g(*b.tree, s);
  const std::vector<gs::Card> board = *gs::parse_cards("QsJh2h9c");
  nlhe::PreflopGame::Deal d{};
  for (int i = 0; i < 200; ++i) {
    gs::mccfr::RngStream rng(5, uint64_t(i), 0, gs::mccfr::RngPurpose::kValuePass);
    g.deal_fixed(rng, d, board);
    gs::CardMask used = 0;
    for (int k = 0; k < 4; ++k) CHECK(d.board[size_t(k)] == board[size_t(k)]);
    for (gs::Card c : d.board) used |= gs::card_bit(c);
    CHECK(__builtin_popcountll(used) == 5);
    for (int seat = 0; seat < 3; ++seat) {
      CHECK(!(d.hole[size_t(seat)].mask() & used));
      used |= d.hole[size_t(seat)].mask();
    }
    CHECK(__builtin_popcountll(used) == 11);
  }
}

// ---------------------------------------------------------------------------------------------------------
// Training: the trainer's postflop infosets are node x bucket; pruning (preflop_scope.md §3.4) skips actions
// at flop and turn decisions only, floors regrets at 1.05 C_I, and keeps deterministic mode deterministic.

namespace {
std::unique_ptr<nlhe::Engine> engine_for(const Built& b, bool prune, uint64_t seed = 3, uint32_t batch = 128) {
  nlhe::GameSettings s;
  s.blueprint = b.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({6, 6, 6}));
  s.prune_c = 0.01;  // a tiny C_I so that a short run prunes
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = seed;
  o.iterations_per_round = 2048;
  o.batch = batch;
  o.epoch_iterations = 4 * o.iterations_per_round;
  o.pruning.enabled = prune;
  o.pruning.start_iteration = 2 * o.iterations_per_round;
  o.pruning.probability = 0.95;
  return std::make_unique<nlhe::Engine>(rules::PreflopTree(*b.tree), s, nullptr, o, 2);
}
}  // namespace

TEST(mc10_training_and_pruning) {
  const Built b = build(make_spot(2, 20, small_postflop()));
  auto plain = engine_for(b, false);
  plain->run_rounds(6);
  CHECK(plain->stats().pruned_actions == 0);
  const uint64_t pre_actions = 169 * uint64_t(b.tree->counts().actions);
  CHECK(plain->infoset_actions() > pre_actions);
  auto pruned = engine_for(b, true);
  pruned->run_rounds(6);
  const auto st = pruned->stats();
  CHECK(st.pruned_actions > 0 && st.pruned_actions < st.prunable_actions && st.prunable_actions < st.traverser_actions);
  auto again = engine_for(b, true);
  again->run_rounds(6);
  CHECK(again->store_hash() == pruned->store_hash());
  CHECK(pruned->store_hash() != plain->store_hash());
  // Floors and where pruning applies: with pruning enabled every update at a flop or turn decision floors the
  // regret at 1.05 C_I (discounting only moves it toward 0); river and preflop decisions have no threshold.
  // The floor applies to the regret a traversal read, so it is exact with batch 1 (a batch's other updates,
  // or Hogwild races, can overshoot it by their own size).
  auto exact = engine_for(b, true, 3, 1);
  exact->run_rounds(3);
  pruned = std::move(exact);
  const nlhe::PreflopGame& g = pruned->game();
  const gs::mccfr::PublicTree& pt = g.tree();
  int floored = 0;
  for (uint32_t node = g.preflop_nodes(); node < pt.size(); ++node) {
    const auto& n = pt.nodes[node];
    if (n.kind != gs::mccfr::NodeKind::kDecision) continue;
    const float c = g.prune_threshold(node);
    if (g.street_slot(node) == 2) {
      CHECK(c == 0.f);
      continue;
    }
    CHECK(c < 0.f);
    for (uint32_t k = 0; k < n.num_classes; ++k) {
      const float* r = pruned->regrets(node, k);
      for (uint32_t a = 0; a < n.num_children; ++a) {
        CHECK(double(r[a]) >= 1.05 * double(c) * 1.0001 - 1e-6);
        floored += double(r[a]) <= 1.05 * double(c) * 0.999;
      }
    }
  }
  CHECK(floored > 0);
  for (uint32_t node = 0; node < g.preflop_nodes(); ++node) CHECK(g.prune_threshold(node) == 0.f);
}

// The game's node values at a postflop node: per combo, the board fixed, every seat's EV finite where reached.
TEST(mc10_postflop_node_values) {
  const Built b = build(make_spot(2, 20, small_postflop()));
  auto e = engine_for(b, false);
  e->run_rounds(4);
  const nlhe::PreflopGame& g = e->game();
  const auto prof = e->average_profile();
  const nlhe::Policy pol{prof, &e->postflop_policy()};
  // Root values: zero-sum without rake.
  const auto rv = nlhe::root_values(g, pol, 20000, 9, nullptr);
  CHECK(std::abs(rv.mean[0] + rv.mean[1]) < 1e-9);
  // The first flop decision of the limped pot (C/X): line = root, C, C/X (flop root), template root.
  int32_t c = -1, cx = -1;
  for (const auto& ed : b.tree->edges(0))
    if (ed.kind == rules::ActKind::kCall) c = ed.child;
  for (const auto& ed : b.tree->edges(c))
    if (ed.kind == rules::ActKind::kCheck) cx = ed.child;
  CHECK(c > 0 && cx > 0);
  const int r = b.bp->root_of_pre(cx);
  CHECK(r >= 0);
  const std::vector<int32_t> line{0, c, cx, int32_t(b.bp->public_id(r, 0))};
  const std::vector<gs::Card> board = *gs::parse_cards("QsJh2h");
  const nlhe::NodeValues nv = nlhe::node_values(g, pol, line, board, 4096, 11, nullptr);
  CHECK(nv.classes == gs::kNumCombos);
  int finite = 0;
  for (int ci = 0; ci < gs::kNumCombos; ++ci) {
    const bool on = gs::combo_mask(ci) & gs::mask_of(board);
    if (on) CHECK(nv.weight[size_t(ci)] == 0);
    finite += std::isfinite(nv.ev[size_t(ci)]);
  }
  CHECK(finite > 900);
}

// ---------------------------------------------------------------------------------------------------------
// The spot layer: tree.postflop entries are checked as the exact engine's sizes trees, at every matched root.

TEST(mc10_check_postflop_entries) {
  json bad = make_spot(2, 100, small_postflop());
  bad["tree"]["postflop"][0]["tree"]["sizes"]["flop"][0]["bet"] = "fifty";
  const gs::spot::CheckResult r = gs::spot::check_preflop(bad.dump());
  const auto* e = r.first_error();
  CHECK(e != nullptr);
  if (e) CHECK(e->pointer.rfind("/tree/postflop/0/tree", 0) == 0);
  CHECK(r.normalized_json.empty());
  // An entry that matches no root is an info, not an error.
  json extra = make_spot(2, 100, small_postflop());
  json e2 = small_postflop()[0];
  e2["when"] = {{"pot_type", {"5bp+"}}, {"players", 2}};
  extra["tree"]["postflop"].push_back(e2);
  const gs::spot::CheckResult r2 = gs::spot::check_preflop(extra.dump());
  CHECK(r2.ok());
}
