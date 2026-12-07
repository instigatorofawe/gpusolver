// E6: hand categories through gs::api (gui_contracts.md §4.2).
// - classify_board() reproduces the hand-written C7 vectors (tests/fixtures/categories/vectors.json) and
//   rejects bad boards;
// - NodeView's kCategories fields (made_category, draw_flags) equal classify_board() at the node's board
//   on the live HU engine (decision, chance, turn through an isomorphic card, river), on a loaded .isol and on the
//   stub; they are empty unless asked for;
// - per-category range weights add up: every combo in a range has a category, blocked combos weigh nothing,
//   and the per-category sums of reach and of reach x strategy give seat_combos and action_combos;
// - isomorphic turn cards give permuted but equal results.
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/combos.hpp"
#include "mini_json.hpp"
#include "session/hu_backend.hpp"

namespace tj = gs::test::json;

namespace {

using namespace gs::api;

const char* kFlop =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s,22","BTN":"QQ,JJ,AKs,98s,KJs,AK,A2s"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

int find_key(const CategoryDefVec& v, const std::string& key) {
  for (const CategoryDef& d : v)
    if (d.key == key) return d.id;
  return -1;
}

I32Vec board_of(const std::string& s) {
  I32Vec b;
  const std::vector<gs::Card> cards = *gs::parse_cards(s);
  for (gs::Card c : cards) b.push_back(int32_t(c));
  return b;
}

// The kCategories fields of `v` equal classify_board() at its board, and the per-category weights add up.
void check_categories(const NodeView& v, const char* what) {
  CHECK(v.status.ok());
  CHECK_EQ(v.made_category.size(), size_t(kNumCombos));
  CHECK_EQ(v.draw_flags.size(), size_t(kNumCombos));
  if (v.made_category.size() != size_t(kNumCombos) || v.draw_flags.size() != size_t(kNumCombos)) {
    std::fprintf(stderr, "  %s: no categories\n", what);
    return;
  }
  const Categories c = classify_board(v.header.board);
  CHECK(c.status.ok());
  CHECK(c.made == v.made_category);
  CHECK(c.draws == v.draw_flags);
  if (v.reach.size() != 2 * size_t(kNumCombos)) return;
  // Every combo with weight has a category; per-category sums give the seat's combos.
  for (int s = 0; s < 2; ++s) {
    std::array<double, kNumMadeCategories> by_made{};
    std::array<double, kNumDrawClasses> by_class{};
    int unclassified = 0;
    for (int i = 0; i < kNumCombos; ++i) {
      const float r = v.reach[size_t(s) * kNumCombos + size_t(i)];
      const uint8_t m = v.made_category[size_t(i)];
      if (m == kNoCategory) {
        unclassified += r > 0;
        CHECK(v.draw_flags[size_t(i)] == 0);
        continue;
      }
      by_made[m] += r;
      by_class[size_t(draw_class_of(v.draw_flags[size_t(i)]))] += r;
    }
    CHECK_EQ(unclassified, 0);
    double tm = 0, tc = 0;
    for (double x : by_made) tm += x;
    for (double x : by_class) tc += x;
    const double combos = v.seat_combos[size_t(s)];
    CHECK_NEAR(tm, combos, 1e-4 * (1 + combos));
    CHECK_NEAR(tc, combos, 1e-4 * (1 + combos));
  }
  // At a decision: per category and action, reach x strategy adds up to the action's combos.
  if (v.header.kind != NodeKind::kDecision || v.strategy.empty()) return;
  const int actor = v.header.actor;
  for (size_t a = 0; a < v.header.actions.size(); ++a) {
    std::array<double, kNumMadeCategories> by_made{};
    for (int i = 0; i < kNumCombos; ++i) {
      const uint8_t m = v.made_category[size_t(i)];
      if (m == kNoCategory) continue;
      by_made[m] +=
          double(v.reach[size_t(actor) * kNumCombos + size_t(i)]) * v.strategy[a * kNumCombos + size_t(i)];
    }
    double t = 0;
    for (double x : by_made) t += x;
    CHECK_NEAR(t, v.action_combos[a], 1e-4 * (1 + v.action_combos[a]));
  }
}

}  // namespace

// The C7 vectors (gui_contracts.md §4.2): classify_board gives each hand its made key, exactly the listed
// draw flags and the draw class.
TEST(api_e6_classify_board_vectors) {
  const CategoryDefs d = category_defs();
  const tj::Value doc =
      tj::parse_file(std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/categories/vectors.json");
  const tj::Value& vs = doc["vectors"];
  CHECK(vs.size() >= 38);
  int bad = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    const tj::Value& v = vs[i];
    const Categories c = classify_board(board_of(v["board"].str));
    CHECK(c.status.ok());
    if (!c.status.ok()) continue;
    const auto hand = *gs::parse_cards(v["hand"].str);
    const int combo = gs::combo_index(hand[0], hand[1]);
    const bool blocked = v["made"].type == tj::Value::Type::kNull;
    const int want_made = blocked ? kNoCategory : find_key(d.made, v["made"].str);
    uint16_t want_draws = 0;
    for (size_t k = 0; k < v["draws"].size(); ++k)
      want_draws = uint16_t(want_draws | (1u << find_key(d.draw_flags, v["draws"][k].str)));
    const int want_class = blocked ? kNoCategory : find_key(d.draw_classes, v["draw_class"].str);
    const int got_made = c.made[size_t(combo)], got_class = c.draw_class[size_t(combo)];
    const uint16_t got_draws = c.draws[size_t(combo)];
    if (got_made != want_made || got_draws != want_draws || got_class != want_class) {
      ++bad;
      std::fprintf(stderr, "  vector %zu %s %s: made %d draws %u class %d, want %d %u %d\n", i,
                   v["board"].str.c_str(), v["hand"].str.c_str(), got_made, unsigned(got_draws), got_class,
                   want_made, unsigned(want_draws), want_class);
    }
  }
  CHECK_EQ(bad, 0);
}

TEST(api_e6_classify_board_contract) {
  const Categories c = classify_board(board_of("QsJh2h"));
  CHECK(c.status.ok());
  CHECK_EQ(c.made.size(), size_t(kNumCombos));
  CHECK_EQ(c.draws.size(), size_t(kNumCombos));
  CHECK_EQ(c.draw_class.size(), size_t(kNumCombos));
  // Names: the keys by id (made) and by bit (draw flags).
  const CategoryDefs d = category_defs();
  CHECK_EQ(c.made_names.size(), size_t(kNumMadeCategories));
  CHECK_EQ(c.draw_names.size(), size_t(kNumDrawFlags));
  for (size_t i = 0; i < c.made_names.size() && i < d.made.size(); ++i)
    CHECK(c.made_names[i] == d.made[i].key);
  for (size_t i = 0; i < c.draw_names.size() && i < d.draw_flags.size(); ++i)
    CHECK(c.draw_names[i] == d.draw_flags[i].key);
  int blocked = 0;
  for (int i = 0; i < kNumCombos; ++i) {
    const bool b =
        (gs::combo_mask(i) & (gs::card_bit(*gs::parse_card("Qs")) | gs::card_bit(*gs::parse_card("Jh")) |
                              gs::card_bit(*gs::parse_card("2h")))) != 0;
    blocked += b;
    CHECK((c.made[size_t(i)] == kNoCategory) == b);
    if (b) {
      CHECK(c.draws[size_t(i)] == 0 && c.draw_class[size_t(i)] == kNoCategory);
    } else {
      CHECK(c.made[size_t(i)] < kNumMadeCategories);
      CHECK(c.draw_class[size_t(i)] == draw_class_of(c.draws[size_t(i)]));
    }
  }
  CHECK_EQ(blocked, kNumCombos - 1176);
  // The river has no draws.
  const Categories r = classify_board(board_of("QsJh2h8c3d"));
  CHECK(r.status.ok());
  for (uint16_t f : r.draws) CHECK(f == 0);
  // Bad boards.
  CHECK(classify_board({}).status.code == Code::kInvalidArgument);
  CHECK(classify_board({0, 1}).status.code == Code::kInvalidArgument);
  CHECK(classify_board({0, 1, 2, 3, 4, 5}).status.code == Code::kInvalidArgument);
  CHECK(classify_board({0, 1, 1}).status.code == Code::kInvalidArgument);
  CHECK(classify_board({0, 1, 52}).status.code == Code::kInvalidArgument);
  CHECK(classify_board({-1, 1, 2}).status.code == Code::kInvalidArgument);
  const Categories e = classify_board({0, 1, 1});
  CHECK(e.made.empty() && e.draws.empty() && e.draw_class.empty());
}

// The live HU engine: flop decision, the chance node (the board before its deal), a turn through either of
// two isomorphic cards, a river node.
TEST(api_e6_nodeview_categories_hu) {
  auto b = std::make_unique<gs::session::HuBackend>();
  gs::session::BuildRequest req;
  req.spot_json = kFlop;
  req.options.threads = 2;
  req.options.engine_json = R"({"backend":"cpu","isomorphism":true})";
  b->build(req, [](const std::string&) {}, [](const std::string&) {});
  b->iterate(10);

  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kReach;
  NodeView plain = b->node(q);
  CHECK(plain.status.ok());
  CHECK(plain.made_category.empty() && plain.draw_flags.empty());  // not asked

  q.fields = kStrategy | kReach | kCategories;
  check_categories(b->node(q), "flop root");
  const NavResult nav = b->navigate(q);
  check_categories(nav.node, "flop root (navigate)");

  q.path = "X/X";  // the turn deal: the flop board
  const NodeView chance = b->node(q);
  CHECK(chance.header.kind == NodeKind::kChance);
  CHECK_EQ(chance.header.board.size(), size_t(3));
  check_categories(chance, "chance");

  // 8c and 8d are isomorphic on QsJh2h: one is solved through the other; the categories follow the display
  // suits, so they are the same up to the club / diamond swap.
  q.path = "X/X/D8c";
  const NodeView c8 = b->node(q);
  q.path = "X/X/D8d";
  const NodeView d8 = b->node(q);
  check_categories(c8, "turn 8c");
  check_categories(d8, "turn 8d");
  // Both resolve to the same solved instance (so one of them is reached through the isomorphism), while each
  // header keeps its own display card: the categories below come from the display board, not the solved one.
  CHECK(!c8.resolved_path.empty());
  CHECK(d8.resolved_path == c8.resolved_path);
  CHECK(c8.header.path != c8.resolved_path || d8.header.path != d8.resolved_path);
  CHECK_EQ(c8.header.board.size(), size_t(4));
  CHECK_EQ(d8.header.board.size(), size_t(4));
  if (c8.header.board.size() == 4 && d8.header.board.size() == 4) {
    CHECK_EQ(int(c8.header.board[3]), int(*gs::parse_card("8c")));
    CHECK_EQ(int(d8.header.board[3]), int(*gs::parse_card("8d")));
  }
  const std::array<uint8_t, 4> swap_cd = {1, 0, 2, 3};
  int bad = 0;
  if (c8.made_category.size() == size_t(kNumCombos) && d8.made_category.size() == size_t(kNumCombos))
    for (int i = 0; i < kNumCombos; ++i) {
      const int j = gs::combo_index(gs::permute_suit(gs::combo_hole(i), swap_cd));
      bad += c8.made_category[size_t(i)] != d8.made_category[size_t(j)] ||
             c8.draw_flags[size_t(i)] != d8.draw_flags[size_t(j)];
    }
  CHECK_EQ(bad, 0);
  // Per-category range shares are equal under the swap.
  if (c8.reach.size() == d8.reach.size() && !c8.reach.empty() &&
      c8.made_category.size() == size_t(kNumCombos) && d8.made_category.size() == size_t(kNumCombos))
    for (int s = 0; s < 2; ++s) {
      std::array<double, kNumMadeCategories> a{}, z{};
      for (int i = 0; i < kNumCombos; ++i) {
        if (c8.made_category[size_t(i)] != kNoCategory)
          a[c8.made_category[size_t(i)]] += c8.reach[size_t(s) * kNumCombos + size_t(i)];
        if (d8.made_category[size_t(i)] != kNoCategory)
          z[d8.made_category[size_t(i)]] += d8.reach[size_t(s) * kNumCombos + size_t(i)];
      }
      for (int m = 0; m < kNumMadeCategories; ++m) CHECK_NEAR(a[size_t(m)], z[size_t(m)], 1e-4);
    }

  q.path = "X/X/D8d/X/X/D3c";
  const NodeView river = b->node(q);
  CHECK(river.status.ok());
  CHECK_EQ(river.header.board.size(), size_t(5));
  check_categories(river, "river");
  for (uint16_t f : river.draw_flags) CHECK(f == 0);
}

// Through the facade: a loaded .isol (the river golden) and the stub engine.
TEST(api_e6_nodeview_categories_facade) {
  Status st;
  Solution* s =
      solution_open(std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/gsol/golden_river.isol", 0, st);
  CHECK(st.ok() && s != nullptr);
  if (s) {
    NodeQuery q;
    q.path = "-";
    q.fields = kStrategy | kReach | kCategories;
    check_categories(s->navigate(q).node, "golden river");
    check_categories(s->node(q), "golden river (node)");
    gs_api_solution_release(s);
  }
  Job* job = job_create("hu_postflop_stub", st);
  CHECK(job != nullptr);
  if (!job) return;
  job->build("", {});
  for (int i = 0; i < 2000 && job->progress(0).state != JobState::kReady; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Solution* live = job->solution();
  CHECK(live != nullptr);
  if (live) {
    NodeQuery q;
    q.path = "X/B18";
    q.fields = kStrategy | kReach | kCategories;
    const NavResult r = live->navigate(q);
    CHECK(r.status.ok());
    CHECK_EQ(r.node.made_category.size(), size_t(kNumCombos));
    const Categories c = classify_board(r.node.header.board);
    CHECK(c.made == r.node.made_category && c.draws == r.node.draw_flags);
    q.fields = kStrategy;
    CHECK(live->navigate(q).node.made_category.empty());
    gs_api_solution_release(live);
  }
  gs_api_job_release(job);
}
