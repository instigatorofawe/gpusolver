// MC14: three-way postflop in a blueprint (docs/design/mc14.md §3-§5): three-way flop roots play the N-seat
// template of their projected three-seat spot, every three-way terminal pays what gs::settle_pots pays (side
// pots, folded seats' chips, antes, rake), training runs over (node, bucket) infosets, the heads-up special case
// of the N-seat builder reproduces the heads-up blueprint (same trees, same deterministic training), and the
// API browses three-way nodes (three live seats, no heads-up-only fields, runout reports refused) and saves /
// reopens them.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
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

// Heads-up entry: one size per street, one raise (as test_blueprint.cpp's small_postflop).
json hu_entry() {
  json e = read_json(kExamples / "hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"][0];
  json& sz = e["tree"]["sizes"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : sz[st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["tree"]["raise_cap"] = {1, 1, 1};
  e["when"]["players"] = 2;
  return e;
}

// The coarse three-way entry of preflop_scope.md §2.5: one bet size (50% pot), raises all-in only. MID plays
// IP's sizes (no entry of its own).
json coarse3_entry() {
  json t = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  return {{"when", {{"players", 3}}}, {"tree", t}};
}

// Three seats [SB, BB, BTN], stacks in bb (per seat), the 6-max preflop rules with three-way flops.
json spot3(std::array<double, 3> stack_bb, bool antes = false, bool rake = false) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  if (antes) s["game"]["ante"] = {{"mode", "each"}, {"amount", 10}};
  if (rake) s["game"]["rake"] = {{"pct", 5}, {"cap", 60}, {"no_flop_no_drop", true}};
  const std::vector<std::string> ids = {"SB", "BB", "BTN"};
  s["seats"] = json::array();
  for (int i = 0; i < 3; ++i) s["seats"].push_back({{"id", ids[size_t(i)]}, {"stack", int(stack_bb[size_t(i)] * 100)}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", preflop_rules()},
               {"postflop", json::array({hu_entry(), coarse3_entry()})}};
  return s;
}

struct Built {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
};
Built build(const json& spot, nlhe::BlueprintOptions o = {}) {
  Built b;
  const gs::spot::CheckResult r = gs::spot::check_preflop(spot.dump());
  if (const auto* e = r.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
  b.normalized = r.normalized_json;
  rules::CompileResult cr = rules::compile_json(b.normalized);
  if (!cr.ok) throw std::runtime_error("compile");
  b.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  b.bp = std::make_shared<const nlhe::Blueprint>(*b.tree, b.normalized, o);
  return b;
}

bool same_nodes(const gs::spot::MultiwayTree& a, const gs::spot::MultiwayTree& b) {
  if (a.size() != b.size()) return false;
  for (uint32_t i = 0; i < a.size(); ++i) {
    const gs::spot::MwNode &x = a.node(i), &y = b.node(i);
    if (x.kind != y.kind || x.street != y.street || x.player != y.player || x.parent != y.parent ||
        !(x.action == y.action) || x.num_children != y.num_children || x.commit != y.commit || x.runout != y.runout)
      return false;
    const auto cx = a.children(i), cy = b.children(i);
    if (!std::equal(cx.begin(), cx.end(), cy.begin(), cy.end())) return false;
  }
  return true;
}

std::unique_ptr<nlhe::Engine> engine_for(const Built& b, uint64_t seed = 3) {
  nlhe::GameSettings s;
  s.blueprint = b.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({6, 6, 6}));
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = seed;
  o.iterations_per_round = 2048;
  o.batch = 128;
  o.epoch_iterations = 4 * o.iterations_per_round;
  o.pruning.enabled = true;
  o.pruning.start_iteration = 2 * o.iterations_per_round;
  return std::make_unique<nlhe::Engine>(rules::PreflopTree(*b.tree), s, nullptr, o, 2);
}

// Every postflop terminal of the blueprint (heads-up and three-way roots; `three_way_only` the latter) against
// gs::settle_pots on `deals` dealt cards per terminal, for every seat. The pot's players and folds come from the
// root and the template node, so a root playing a template of another player count fails here. Returns the deals
// checked; counts side pots and showdowns after a postflop fold.
struct SettleCounts {
  int checked = 0, side_pots = 0, post_folds = 0, heads_up = 0, mismatches = 0;
};
SettleCounts check_settle_pots(const Built& b, const nlhe::GameSettings& gs_, bool three_way_only, int deals) {
  SettleCounts out;
  const nlhe::PreflopGame g(*b.tree, gs_);
  const gs::mccfr::PublicTree& pt = g.tree();
  const int n = g.num_players();
  const auto dead = b.tree->dead();
  nlhe::PreflopGame::Deal d{};
  for (uint32_t node = g.preflop_nodes(); node < pt.size(); ++node) {
    if (pt.nodes[node].kind != gs::mccfr::NodeKind::kTerminal) continue;
    const auto [r, tnode] = b.bp->locate(node);
    const nlhe::PostflopRoot& root = b.bp->root(r);
    if (three_way_only && root.players != 3) {
      CHECK(g.multiway_terminal(node) == nullptr);
      continue;
    }
    CHECK((g.multiway_terminal(node) != nullptr) == (root.players == 3));
    const gs::spot::MwNode& tn = b.bp->mw_tree_of(r).node(tnode);
    if (std::popcount(unsigned(tn.folded)) == 1 && tn.kind == gs::NodeKind::kShowdown) ++out.post_folds;
    for (int k = 0; k < deals; ++k) {
      gs::mccfr::RngStream rng(23, node, uint32_t(k), gs::mccfr::RngPurpose::kTraversal);
      g.deal(rng, d);
      gs::PotInput in;
      in.num_seats = n;
      in.saw_flop = true;
      in.players_saw_flop = root.players;
      in.odd_chip_unit = 1;
      std::array<gs::HandRank, gs::kMaxSeats> ranks{};
      for (int s = 0; s < n; ++s) {
        in.dead[size_t(s)] = dead[size_t(s)];
        const int p = root.player_of(s);
        // The seat's chips: before the flop (the preflop tree) plus its template commitment.
        in.committed[size_t(s)] = gs::Chips(std::llround(g.paid_at(uint32_t(root.pre), s))) - dead[size_t(s)] +
                                  (p >= 0 ? tn.commit[size_t(p)] : 0);
        if (p < 0 || ((tn.folded >> p) & 1)) in.folded |= 1u << s;
        std::array<gs::Card, 7> cards{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2};
        std::copy(d.board.begin(), d.board.end(), cards.begin() + 2);
        ranks[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(cards.data(), 7));
      }
      const gs::Pots pots = gs::build_pots(in);
      if (pots.count > 1) ++out.side_pots;
      const gs::Settlement st = gs::settle_pots(in, std::span<const gs::HandRank>(ranks.data(), size_t(n)), gs_.rake);
      double sum = 0;
      bool bad = false;
      for (int s = 0; s < n; ++s) {
        const double u = g.utility(node, s, d);
        sum += u;
        if (std::abs(u - st.net[size_t(s)]) > 1e-9) {
          if (out.mismatches < 5)
            std::fprintf(stderr, "node %u (root %s, %d players) seat %d: utility %.6f, settle_pots %.6f\n", node,
                         b.tree->path(root.pre).c_str(), root.players, s, u, st.net[size_t(s)]);
          bad = true;
        }
      }
      if (bad) ++out.mismatches;
      if (!(gs_.rake.rate > 0)) CHECK(std::abs(sum) < 1e-9);
      ++out.checked;
      if (root.players == 2) ++out.heads_up;
    }
  }
  return out;
}

}  // namespace

// The blueprint's three-way roots: seats in postflop order, chips at risk, the template = the N-seat builder on
// the root's projected three-seat spot (check_multiway accepts it), shared by equal (entry, pot, risks).
TEST(mc14_blueprint_three_way_roots) {
  for (auto stacks : std::vector<std::array<double, 3>>{{30, 30, 30}, {30, 12, 50}}) {
    const Built b = build(spot3(stacks));
    const nlhe::Blueprint& bp = *b.bp;
    CHECK(bp.has_multiway());
    const auto& c = bp.counts();
    std::printf("  stacks %g/%g/%g bb: %lld roots (%lld three-way), %lld templates, %lld postflop nodes (%lld "
                "three-way)\n",
                stacks[0], stacks[1], stacks[2], (long long)c.roots, (long long)c.multiway_roots,
                (long long)c.templates, (long long)c.nodes, (long long)c.multiway_nodes);
    CHECK(c.multiway_roots > 0 && c.multiway_roots < c.roots);
    int three = 0;
    for (int r = 0; r < int(bp.roots().size()); ++r) {
      const nlhe::PostflopRoot& root = bp.root(r);
      const rules::Node& nd = b.tree->node(root.pre);
      CHECK(root.players == int(nd.live));
      if (root.players != 3) {
        CHECK(bp.heads_up_template(root.tmpl));
        continue;
      }
      ++three;
      CHECK(!bp.heads_up_template(root.tmpl));
      CHECK(root.seat[0] < root.seat[1] && root.seat[1] < root.seat[2]);
      for (int k = 0; k < 3; ++k) CHECK(b.tree->is_live(root.pre, root.seat[size_t(k)]));
      const json proj = json::parse(bp.root_spot_n(r, "QsJh2h"));
      CHECK(proj["seats"].size() == 3 && proj["start"]["pot"].get<int64_t>() == root.pot);
      for (int k = 0; k < 3; ++k) {
        CHECK(proj["seats"][size_t(k)]["stack"].get<int64_t>() == root.behind[size_t(k)]);
        CHECK(proj["seats"][size_t(k)]["id"] == b.tree->spot().ids[root.seat[size_t(k)]]);
      }
      const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(proj.dump());
      CHECK(same_nodes(gs::spot::MultiwayTree(ms.tree), bp.mw_tree_of(r)));
      bool threw = false;
      try {
        (void)bp.tree_of(r);
      } catch (const std::logic_error&) {
        threw = true;
      }
      CHECK(threw);
    }
    CHECK(three == c.multiway_roots);
  }
}

// Review fix, coarse by default: an entry without `players` gives its sizes to the heads-up roots only; the
// three-way roots it matches play the coarse three-way menu (the same trees as an explicit coarse entry with
// "players": 3), never the heads-up menu; check_spot warns at the entry.
TEST(mc14_coarse_three_way_by_default) {
  json s = spot3({30, 12, 50});
  json any = hu_entry();
  any["when"].erase("players");
  s["tree"]["postflop"] = json::array({any});
  const Built a = build(s);                   // one entry, no `players`
  const Built b = build(spot3({30, 12, 50}));  // heads-up entry + explicit coarse three-way entry
  CHECK(a.bp->roots().size() == b.bp->roots().size());
  int three = 0;
  for (int r = 0; r < int(a.bp->roots().size()) && r < int(b.bp->roots().size()); ++r) {
    CHECK(a.bp->root(r).players == b.bp->root(r).players);
    CHECK(same_nodes(a.bp->mw_tree_of(r), b.bp->mw_tree_of(r)));
    if (a.bp->root(r).players != 3) continue;
    ++three;
    CHECK(json::parse(a.bp->root_spot_n(r, "QsJh2h"))["tree"] == json::parse(gs::spot::kCoarseThreeWayTree));
  }
  CHECK(three > 0);
  const gs::spot::CheckResult cr = gs::spot::check_preflop(s.dump());
  bool warned = false;
  for (const auto& d : cr.diagnostics)
    warned = warned || (d.severity == 1 && d.pointer == "/tree/postflop/0" &&
                        d.message.find("coarse three-way") != std::string::npos);
  CHECK(cr.ok() && warned);
}

// Every three-way postflop terminal pays what gs::settle_pots pays on the dealt cards, for every seat: side pots
// from unequal stacks, a seat folded postflop (its chips dead, never eligible), antes, rake with the three-way cap.
TEST(mc14_three_way_payoffs_equal_settle_pots) {
  for (const bool rake : {false, true}) {
    const Built b = build(spot3({30, 12, 50}, /*antes=*/true, rake));
    nlhe::GameSettings gs_;
    gs_.blueprint = b.bp;
    gs_.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
    if (rake) {
      gs_.rake.rate = 0.05;
      gs_.rake.cap = 60;
    }
    const SettleCounts c = check_settle_pots(b, gs_, /*three_way_only=*/true, 4);
    std::printf("  rake %d: %d three-way terminal deals checked, %d with side pots, %d showdowns after a fold\n",
                int(rake), c.checked, c.side_pots, c.post_folds);
    CHECK(c.mismatches == 0);
    CHECK(c.checked > 1000);
    CHECK(c.side_pots > 100);
    CHECK(c.post_folds > 10);
  }
}

// Review fix (blocker): templates are shared by (players, entry, pot, chips at risk). A heads-up root's risks
// {eff, eff, 0} equal those of a three-way root whose last player is all-in before the flop; with one entry for both
// (no `players`), the same pot and stacks, the two must still get templates of their own player count. The spot
// of the review: SB 37.5 / BB 35.5 / CO 3 / BTN 35.5 bb, three-way flops, one entry without `players` (here the
// coarse menu, which three-way roots play by default anyway). Every postflop terminal of both kinds of root pays
// what settle_pots pays, heads-up roots included.
TEST(mc14_mixed_blueprint_template_players) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["seats"] = json::array({{{"id", "SB"}, {"stack", 3750}},
                            {{"id", "BB"}, {"stack", 3550}},
                            {{"id", "CO"}, {"stack", 300}},
                            {{"id", "BTN"}, {"stack", 3550}}});
  s["start"] = {{"street", "preflop"}};
  json entry = coarse3_entry();
  entry.erase("when");
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", preflop_rules()},
               {"postflop", json::array({entry})}};
  const Built b = build(s);
  const nlhe::Blueprint& bp = *b.bp;
  // The collision exists: a heads-up and a three-way root with the same entry, pot and risks.
  int collisions = 0;
  for (const auto& a : bp.roots())
    for (const auto& c : bp.roots()) {
      if (a.players != 2 || c.players != 3 || a.entry != c.entry || a.pot != c.pot) continue;
      std::array<int64_t, 3> ra{a.eff, a.eff, 0}, rc = c.behind;
      if (ra == rc) ++collisions;
    }
  std::printf("  %lld roots (%lld three-way), %lld templates, %d heads-up / three-way pairs with equal keys\n",
              (long long)bp.counts().roots, (long long)bp.counts().multiway_roots, (long long)bp.counts().templates,
              collisions);
  CHECK(collisions > 0);
  for (int r = 0; r < int(bp.roots().size()); ++r) {
    const nlhe::PostflopRoot& root = bp.root(r);
    CHECK(bp.mw_tree_of(r).players() == root.players);
    CHECK(bp.heads_up_template(root.tmpl) == (root.players == 2));
  }
  for (const bool rake : {false, true}) {
    nlhe::GameSettings gs_;
    gs_.blueprint = b.bp;
    gs_.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
    if (rake) {
      gs_.rake.rate = 0.05;
      gs_.rake.cap = 60;
    }
    const SettleCounts c = check_settle_pots(b, gs_, /*three_way_only=*/false, 2);
    std::printf("  rake %d: %d terminal deals (%d heads-up), %d with side pots, %d showdowns after a fold\n", int(rake),
                c.checked, c.heads_up, c.side_pots, c.post_folds);
    CHECK(c.mismatches == 0);
    CHECK(c.heads_up > 1000 && c.checked - c.heads_up > 1000);
  }
}

// Heads-up roots of a mixed blueprint (review minor): every heads-up and three-way terminal of the 3-seat spots
// against settle_pots, antes and rake included.
TEST(mc14_mixed_blueprint_heads_up_payoffs) {
  for (auto stacks : std::vector<std::array<double, 3>>{{30, 30, 30}, {30, 12, 50}}) {
    const Built b = build(spot3(stacks, /*antes=*/true, /*rake=*/true));
    nlhe::GameSettings gs_;
    gs_.blueprint = b.bp;
    gs_.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
    gs_.rake.rate = 0.05;
    gs_.rake.cap = 60;
    const SettleCounts c = check_settle_pots(b, gs_, /*three_way_only=*/false, 2);
    std::printf("  stacks %g/%g/%g bb: %d terminal deals, %d heads-up\n", stacks[0], stacks[1], stacks[2], c.checked,
                c.heads_up);
    CHECK(c.mismatches == 0);
    CHECK(c.heads_up > 500);
  }
}

// The public tree at three-way nodes: actors are the template players' seats, a postflop fold exits the seat for
// the rest of the hand, a seat's chips at a node are its preflop chips plus its template commitment.
TEST(mc14_three_way_public_tree) {
  const Built b = build(spot3({30, 30, 30}));
  nlhe::GameSettings s;
  s.blueprint = b.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
  const nlhe::PreflopGame g(*b.tree, s);
  const gs::mccfr::PublicTree& pt = g.tree();
  int decisions_after_fold = 0;
  for (uint32_t node = g.preflop_nodes(); node < pt.size(); ++node) {
    const auto [r, at] = b.bp->locate(node);
    const nlhe::PostflopRoot& root = b.bp->root(r);
    if (root.players != 3) continue;
    const gs::spot::MwNode& tn = b.bp->mw_tree_of(r).node(at);
    const gs::mccfr::PublicNode& p = pt.nodes[node];
    for (int k = 0; k < 3; ++k) {
      const int seat = root.seat[size_t(k)];
      CHECK(((p.exited >> seat) & 1) == ((tn.folded >> k) & 1));
      CHECK(g.paid_at(node, seat) == g.paid_at(uint32_t(root.pre), seat) + tn.commit[size_t(k)]);
    }
    if (p.kind == gs::mccfr::NodeKind::kDecision) {
      CHECK(p.actor == root.seat[tn.player]);
      CHECK(p.num_classes == 4);
      if (tn.folded) ++decisions_after_fold;
      if (tn.street != gs::Street::kRiver) CHECK(g.prune_threshold(node) < 0);
    }
  }
  CHECK(decisions_after_fold > 0);
}

// Training smoke: three-way infosets are trained (deterministic mode repeats bit for bit) and the average
// strategy of a three-way flop decision is a distribution per bucket.
TEST(mc14_three_way_training_smoke) {
  const Built b = build(spot3({30, 30, 30}));
  auto e1 = engine_for(b);
  e1->run_rounds(3);
  auto e2 = engine_for(b);
  e2->run_rounds(3);
  CHECK(e1->store_hash() == e2->store_hash());
  int r3 = -1;
  for (int r = 0; r < int(b.bp->roots().size()) && r3 < 0; ++r)
    if (b.bp->root(r).players == 3) r3 = r;
  CHECK(r3 >= 0);
  if (r3 < 0) return;
  const uint32_t flop = b.bp->public_id(r3, 0);
  const nlhe::PostflopPolicy& pol = e1->postflop_policy();
  const int A = b.bp->mw_tree_of(r3).node(0).num_children;
  std::vector<double> row(size_t(A), 0.0);
  for (uint32_t bucket = 0; bucket < 6; ++bucket) {
    pol.row(flop, bucket, row.data());
    double sum = 0;
    for (double x : row) {
      CHECK(x >= 0);
      sum += x;
    }
    CHECK(std::abs(sum - 1) < 1e-9);
  }
}

// The heads-up special case: building the heads-up templates with the N-seat builder gives the same trees and the
// same deterministic training, bit for bit (the heads-up blueprint's postflop is reproduced).
TEST(mc14_heads_up_builder_reproduces_blueprint) {
  json s = spot3({30, 30, 30});
  s["tree"]["max_postflop_players"] = 2;
  s["tree"]["postflop"] = json::array({hu_entry()});
  const Built a = build(s);
  const Built b = build(s, nlhe::BlueprintOptions{true});
  CHECK(a.bp->num_templates() == b.bp->num_templates() && a.bp->total_nodes() == b.bp->total_nodes());
  for (int t = 0; t < a.bp->num_templates(); ++t) CHECK(same_nodes(a.bp->mw_template(t), b.bp->mw_template(t)));
  auto ea = engine_for(a), eb = engine_for(b);
  ea->run_rounds(3);
  eb->run_rounds(3);
  CHECK(ea->store_hash() == eb->store_hash());
}

// ---------------------------------------------------------------------------------------------------------
// The API at three-way nodes: build with synthetic buckets, browse (three live seats, per-seat values, the
// heads-up-only fields left out), runout reports refused, the gs.sol/2 blueprint save reopens the same strategy.

namespace {
template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<gs::api::Job, gs_api_job_release>;
using SolRef = Ref<gs::api::Solution, gs_api_solution_release>;

gs::api::Progress wait_for(gs::api::Job& j, gs::api::JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  gs::api::Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == gs::api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

const std::string kOpts3 =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("value_deals":1024,"metric_deals":1024,"showdown":"dealt"})";

gs::api::NavResult nav3(gs::api::Solution& s, const std::string& path, uint32_t fields) {
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = true;
  return s.navigate(q);
}
}  // namespace

TEST(mc14_api_three_way_browse_save_open) {
  using namespace gs::api;
  const json sp = spot3({20, 20, 20});
  const Built b = build(sp);
  std::string root_path;
  for (const auto& r : b.bp->roots())
    if (r.players == 3 && root_path.empty()) root_path = b.tree->path(r.pre);
  CHECK(!root_path.empty());
  if (root_path.empty()) return;
  Status cs;
  JobRef job(job_create("nlhe_mccfr", cs));
  CHECK(bool(job));
  CHECK(job->build(sp.dump(), {"nlhe_mccfr", 2, Performance::kBalanced, kOpts3}).ok());
  CHECK(wait_for(*job.p, JobState::kReady).state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 2;
  job->go(t);
  CHECK(wait_for(*job.p, JobState::kFinished).state == JobState::kFinished);
  SolRef live(job->solution());

  // The three-way flop root: postflop goes on, every seat is live.
  const NavResult fr = nav3(*live.p, root_path, kReach);
  CHECK(fr.status.ok() && fr.node.flags.postflop == PostflopState::kAvailable);
  CHECK(fr.node.live_seats.size() == 3);
  // A three-way flop decision.
  const std::string flop = root_path + "/DQsJh2h";
  constexpr uint32_t kAll = kStrategy | kReach | kValues | kActionValues | kEquity | kMatchups | kCategories;
  const NavResult f = nav3(*live.p, flop, kAll);
  if (!f.status.ok()) std::fprintf(stderr, "flop: %s\n", f.status.message.c_str());
  CHECK(f.status.ok() && f.node.header.street == Street::kFlop && f.node.header.kind == NodeKind::kDecision);
  const NodeView& v = f.node;
  const nlhe::PostflopRoot* root = nullptr;
  for (const auto& r : b.bp->roots())
    if (b.tree->path(r.pre) == root_path) root = &r;
  CHECK(v.live_seats == (I32Vec{root->seat[0], root->seat[1], root->seat[2]}));
  CHECK(v.header.actor == root->seat[0]);
  CHECK(v.flags.abstracted && !v.flags.runouts && v.flags.pot_players == 3);
  // UA4 (gui_contracts.md §4.21): the pot's seats; joint weights, three-way equity and card-removal frequencies for
  // the three live seats. The seats' equities are shares of one joint distribution: they add up to 1.
  CHECK(v.pot_seats == v.live_seats);
  CHECK(v.matchups.size() == v.seats.size() * size_t(gs::kNumCombos));
  CHECK(v.equity.size() == v.seats.size() * size_t(gs::kNumCombos) && v.seat_equity.size() == v.seats.size());
  CHECK(v.action_freq_real.size() == v.header.actions.size());
  {
    double sum = 0;
    for (int32_t s : v.live_seats) sum += v.seat_equity[size_t(s)];
    CHECK_NEAR(sum, 1.0, 1e-3);
    double fr_sum = 0;
    for (double x : v.action_freq_real) fr_sum += x;
    CHECK_NEAR(fr_sum, 1.0, 1e-6);
  }
  const size_t A = v.header.actions.size();
  CHECK(A >= 2 && v.strategy.size() == A * gs::kNumCombos && v.bucket.size() == size_t(gs::kNumCombos));
  CHECK(v.ev.size() == 3 * size_t(gs::kNumCombos) && v.seat_ev.size() == 3 && v.values_estimated);
  CHECK(v.header.stacks.size() == 3 && v.header.pot == fr.node.header.pot);
  CHECK(live_seat_view(v).seats.size() == 3);  // no two-seat form
  // Lines through a fold: after the first seat checks and the second bets, the third folds and the hand goes on
  // between the other two (live seats shrink; the folded seat's chips stay in the pot).
  const std::string bet = flop + "/X/" + v.header.actions.back().token;
  const NavResult afterbet = nav3(*live.p, bet, kStrategy | kReach);
  CHECK(afterbet.status.ok() && afterbet.node.header.actor == root->seat[2]);
  const NavResult fold = nav3(*live.p, bet + "/F", kStrategy | kReach | kValues);
  CHECK(fold.status.ok() && fold.node.header.kind == NodeKind::kDecision);
  CHECK(fold.node.live_seats == (I32Vec{root->seat[0], root->seat[1]}));
  CHECK(!fold.node.flags.runouts && fold.node.matchups.empty());
  // Review fix: the pot stays a pot of three (the folded hand's cards are dead): no two-seat form.
  CHECK(fold.node.flags.pot_players == 3);
  CHECK(live_seat_view(fold.node).seats.size() == fold.node.seats.size());
  // UA4: the pot's seats stay three; the two live seats' equities (the folded hand dead) add up to 1, the folded
  // seat has none.
  {
    const NavResult fe = nav3(*live.p, bet + "/F", kReach | kEquity | kMatchups);
    CHECK(fe.status.ok() && fe.node.pot_seats == v.pot_seats && fe.node.seat_equity.size() == fe.node.seats.size());
    if (fe.status.ok() && fe.node.seat_equity.size() == fe.node.seats.size()) {
      const auto& e = fe.node.seat_equity;
      CHECK_NEAR(e[size_t(root->seat[0])] + e[size_t(root->seat[1])], 1.0, 1e-3);
      CHECK(e[size_t(root->seat[2])] == 0.0);
    }
  }
  // UA4 review fix: the first seat folds too: a fold terminal with one seat left browses as in MC14 for any fields
  // (no showdown: no joint weights or equity, nothing thrown).
  for (const uint32_t fields : {0u, uint32_t(kStrategy), kAll}) {
    const NavResult ff = nav3(*live.p, bet + "/F/F", fields);
    if (!ff.status.ok()) std::fprintf(stderr, "fold-fold (%u): %s\n", fields, ff.status.message.c_str());
    CHECK(ff.status.ok() && ff.node.header.kind == NodeKind::kTerminalFold);
    CHECK(ff.node.live_seats == (I32Vec{root->seat[1]}) && ff.node.pot_seats == v.pot_seats);
    CHECK(ff.node.flags.pot_players == 3 && ff.node.matchups.empty() && ff.node.equity.empty());
    CHECK(ff.node.seat_equity.empty() && ff.node.eqr.empty() && ff.node.action_freq_real.empty());
  }
  // Runout reports refuse three-way pots, and two-way ones inside them (the turn after the fold and a call).
  const RunoutReport rr = live->runouts(flop + "/X/X/X/D*", kStrategy);
  CHECK(rr.status.code == Code::kUnsupported);
  const NavResult fold_call = nav3(*live.p, bet + "/F/C", kReach);
  CHECK(fold_call.status.ok() && fold_call.node.header.kind == NodeKind::kChance);
  CHECK(fold_call.node.live_seats.size() == 2 && fold_call.node.flags.pot_players == 3);
  const RunoutReport rr2 = live->runouts(bet + "/F/C/D*", kStrategy);
  CHECK(rr2.status.code == Code::kUnsupported);
  // A heads-up root of the same blueprint: a pot of two, runouts served.
  std::string hu_path;
  for (const auto& r : b.bp->roots())
    if (r.players == 2 && hu_path.empty()) hu_path = b.tree->path(r.pre);
  CHECK(!hu_path.empty());
  const NavResult hu = nav3(*live.p, hu_path + "/DQsJh2h", kReach);
  CHECK(hu.status.ok() && hu.node.flags.pot_players == 2 && hu.node.flags.runouts && hu.node.live_seats.size() == 2);
  const RunoutReport rh = live->runouts(hu_path + "/DQsJh2h/X/X/D*", kReach);
  if (!rh.status.ok()) std::fprintf(stderr, "heads-up runouts: %s\n", rh.status.message.c_str());
  CHECK(rh.status.ok());
  // 3-way flop projection: a three-way flop root projects to a 3-seat postflop spot (including paths below a
  // postflop fold that leaves two live seats); a heads-up root of the same blueprint still projects to 2 seats.
  const Projection p3 = live->project(flop);
  if (!p3.status.ok()) std::fprintf(stderr, "three-way projection: %s\n", p3.status.message.c_str());
  CHECK(p3.status.ok() && p3.seats.size() == 3 && p3.projected_path == "-");
  CHECK(json::parse(p3.derived_from_json)["kind"] == "mw3_flop_projection");
  const Projection p3_fold = live->project(bet + "/F");
  CHECK(p3_fold.status.ok() && p3_fold.seats.size() == 3 && p3_fold.spot_key == p3.spot_key);
  const Projection hp = live->project(hu_path + "/DQsJh2h");
  if (!hp.status.ok()) std::fprintf(stderr, "heads-up projection: %s\n", hp.status.message.c_str());
  CHECK(hp.status.ok() && hp.seats.size() == 2);
  const ChanceView ch = live->chance(flop + "/X/X/X");
  CHECK(ch.status.ok() && ch.cards_per_deal == 1 && ch.street == Street::kTurn);
  // Save and reopen.
  const fs::path dir = fs::temp_directory_path() / "gpusolver_mc14_tests";
  fs::create_directories(dir);
  const std::string file = (dir / "bp3.gsol").string();
  CHECK(job->save(file, SaveMode::kStandard).status.ok());
  Status os;
  SolRef opened(solution_open(file, kLoadDefault, os));
  CHECK(os.ok() && bool(opened));
  if (!opened) return;
  const NavResult g = nav3(*opened.p, flop, kStrategy | kReach);
  CHECK(g.status.ok() && g.node.live_seats == v.live_seats);
  double maxd = 0;
  for (size_t i = 0; i < v.strategy.size() && i < g.node.strategy.size(); ++i)
    maxd = std::max(maxd, double(std::abs(v.strategy[i] - g.node.strategy[i])));
  CHECK(g.node.strategy.size() == v.strategy.size() && maxd < 1e-6);
  CHECK(nav3(*opened.p, bet + "/F", kStrategy).node.live_seats == fold.node.live_seats);
  CHECK(nav3(*opened.p, bet + "/F/F", kAll).status.ok());  // UA4 review fix: one seat left
}
