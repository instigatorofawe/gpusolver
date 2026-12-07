// U7: the hand filter (src/app/filter_set.hpp): the expression grammar, the canonical form of explorer picks,
// masks against brute-force predicates over the C7 fixtures, the suit rows and the ViewState codec.
#include <cmath>
#include <functional>

#include "app/filter_set.hpp"
#include "app/hand_math.hpp"
#include "app/view_state.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;

#define CHECK_STR(a, b)                                                                      \
  do {                                                                                       \
    const std::string gs_a_ = (a), gs_b_ = (b);                                              \
    if (gs_a_ != gs_b_) ::gs::test::report(__FILE__, __LINE__, "CHECK_STR(" #a "): \"" + gs_a_ + "\" vs \"" + gs_b_ + "\""); \
  } while (0)
namespace api = gs::api;

namespace {

// The flop-turn node with values and equity, plus its categories (the same node's kCategories fixture).
api::NodeView node_with_categories() {
  api::NodeView n = test::load_nav("nav_X_B18_C_D8d").node;
  const api::NodeView c = test::load_nav("v02_nav_categories_X_B18_C_D8d").node;
  n.made_category = c.made_category;
  n.draw_flags = c.draw_flags;
  return n;
}

int count(const std::vector<uint8_t>& m) {
  int k = 0;
  for (const uint8_t x : m) k += x != 0;
  return k;
}

}  // namespace

TEST(app_filter_parse_forms) {
  const CustomGroups custom = {{"TRASH", "(nothing) && (no_draw)"}, {"not trash", "!((nothing) && (no_draw))"}};
  for (const char* e : {"(top_pair)", "(two_pair || top_pair || underpair) && (flush_draw)", "(!third_pair && !low_pair)",
                        "!((nothing) && (no_draw))", "eq > 75", "(eq >= 50 && eq < 75)", "ev < 25", "ev >= 100",
                        "A", "Q", "AKs", "QQ+", "AhKh", "A5s-A2s", "\"TRASH\"", "!\"TRASH\" && top_pair",
                        "TRASH || set", "made:top_pair", "draw:flush_draw", "flag:flush_draw", "flag:backdoor_flush_draw",
                        "backdoor_draw", "bdfd_2card || bdfd_1card", "overcards", "(eq > 75) && !\"TRASH\"",
                        "a||b", "top_pair&&flush_draw", "!!top_pair", "((top_pair))", "eq<=25 || ev>=50"}) {
    const FilterParse p = parse_filter(e, custom);
    if (std::string(e) == "a||b") {
      CHECK(!p.ok());
      continue;
    }
    if (!p.ok()) std::printf("  %s: %s @%d\n", e, p.error.c_str(), p.error_pos);
    CHECK(p.ok());
    CHECK(p.expr.has_value());
  }
  CHECK(!parse_filter("", custom).expr.has_value());
  CHECK(parse_filter("   ", custom).ok());
  // Ranks are upper case: "t" (the start of "top_pair") is not tens.
  CHECK(parse_filter("T", custom).ok());
  CHECK(!parse_filter("t", custom).ok());
  CHECK(!parse_filter("a", custom).ok());
}

TEST(app_filter_parse_errors) {
  const CustomGroups none;
  struct Case {
    const char* text;
    int pos;
  };
  for (const Case c : {Case{"foo", 0}, Case{"top_pair &&", 11}, Case{"(top_pair", 9}, Case{"top_pair)", 8},
                       Case{"eq > x", 5}, Case{"\"NOPE\"", 0}, Case{"top_pair flush_draw", 9}, Case{"made:nope", 5}}) {
    const FilterParse p = parse_filter(c.text, none);
    CHECK(!p.ok());
    CHECK_EQ(p.error_pos, c.pos);
  }
  // Custom-group cycles are errors.
  const CustomGroups cyc = {{"A1", "\"B1\" || set"}, {"B1", "\"A1\""}};
  CHECK(!parse_filter("\"A1\"", cyc).ok());
  const CustomParse cp = parse_custom_groups("A1; \"B1\" || set\nB1; \"A1\"\n");
  CHECK_EQ(cp.groups.size(), size_t(2));
  CHECK(!cp.errors.empty());
}

TEST(app_filter_picks_canonical) {
  FilterSet f;
  f = toggled_pick(f, "made:top_pair", false);
  CHECK_STR(filter_expression(f), std::string("(top_pair)"));
  f = toggled_pick(f, "made:two_pair", false);
  f = toggled_pick(f, "made:underpair", false);
  f = toggled_pick(f, "draw:flush_draw", false);
  CHECK_STR(filter_expression(f), std::string("(two_pair || top_pair || underpair) && (flush_draw)"));
  f = toggled_pick(f, "made:underpair", false);  // a second click removes it
  CHECK_STR(filter_expression(f), std::string("(two_pair || top_pair) && (flush_draw)"));
  FilterSet n;
  n = toggled_pick(n, "made:third_pair", true);
  n = toggled_pick(n, "made:low_pair", true);
  CHECK_STR(filter_expression(n), std::string("(!third_pair && !low_pair)"));
  n = toggled_pick(n, "made:third_pair", false);  // the other polarity replaces it
  CHECK_EQ(n.picks.size(), size_t(2));
  CHECK_STR(filter_expression(n), std::string("(third_pair) && (!low_pair)"));
  FilterSet b;
  b = toggled_pick(b, "eq:75-", false);
  CHECK_STR(filter_expression(b), std::string("(eq >= 75)"));
  b = toggled_pick(b, "eq:50-75", false);
  CHECK_STR(filter_expression(b), std::string("(eq >= 75 || (eq >= 50 && eq < 75))"));
  b = toggled_pick(b, "ev:-25", true);
  CHECK_STR(filter_expression(b), std::string("(eq >= 75 || (eq >= 50 && eq < 75)) && (!(ev < 25))"));
  // Every canonical form parses.
  for (const FilterSet* x : {&f, &n, &b}) CHECK(parse_filter(filter_expression(*x), {}).expr.has_value());
  // A typed expression is replaced by clicks, and clicks by a typed expression.
  FilterSet t = with_typed(f, "A");
  CHECK(t.picks.empty());
  CHECK_STR(filter_expression(t), std::string("A"));
  t = toggled_pick(t, "made:set", false);
  CHECK(t.typed.empty());
  CHECK_STR(filter_expression(t), std::string("(set)"));
}

TEST(app_filter_mask_brute_force) {
  const api::NodeView n = node_with_categories();
  const CustomGroups custom = {{"TRASH", "(nothing) && (no_draw)"}};
  for (int seat = 0; seat < 2; ++seat) {
    const ComboFacts f(n, seat);
    const float* eq = hand_row(n.equity, seat);
    const float* ev = hand_row(n.ev, seat);
    struct Case {
      const char* text;
      std::function<bool(int)> pred;
    };
    const auto made = [&](int c) { return int(n.made_category[size_t(c)]); };
    const auto dc = [&](int c) { return api::draw_class_of(n.draw_flags[size_t(c)]); };
    const auto cat = [&](int c) { return n.made_category[size_t(c)] != api::kNoCategory; };
    const std::vector<Case> cases = {
        {"top_pair", [&](int c) { return cat(c) && made(c) == int(api::MadeCategory::kTopPair); }},
        {"(two_pair || top_pair) && (flush_draw)",
         [&](int c) {
           return cat(c) && (made(c) == int(api::MadeCategory::kTwoPair) || made(c) == int(api::MadeCategory::kTopPair)) &&
                  dc(c) == int(api::DrawClass::kFlushDraw);
         }},
        {"!(nothing) || no_draw",
         [&](int c) { return !(cat(c) && made(c) == 0) || (cat(c) && dc(c) == int(api::DrawClass::kNoDraw)); }},
        {"\"TRASH\"", [&](int c) { return cat(c) && made(c) == 0 && dc(c) == int(api::DrawClass::kNoDraw); }},
        {"eq > 75", [&](int c) { return 100.0 * eq[c] > 75; }},
        {"ev < 25", [&](int c) { return 100.0 * ev[c] / double(n.header.pot) < 25; }},
        {"backdoor_draw", [&](int c) { return cat(c) && dc(c) == int(api::DrawClass::kBackdoor); }},
        {"A", [&](int c) { const auto cc = combo_table()[size_t(c)]; return card_rank(cc.lo) == 12 || card_rank(cc.hi) == 12; }},
    };
    for (const auto& cs : cases) {
      FilterSet fs;
      fs.typed = cs.text;
      const HandFilter h = HandFilter::compile(fs, custom);
      CHECK(h.error().empty());
      const std::vector<uint8_t> m = h.mask(n, seat);
      int bad = 0;
      for (int c = 0; c < kNumCombos; ++c) bad += (m[size_t(c)] != 0) != cs.pred(c);
      if (bad) std::printf("  %s seat %d: %d mismatches\n", cs.text, seat, bad);
      CHECK_EQ(bad, 0);
    }
  }
  // The backdoor split rows partition the engine's backdoor class.
  for (int c = 0; c < kNumCombos; ++c) {
    if (n.made_category[size_t(c)] == api::kNoCategory) continue;
    const DrawRow r = draw_row_of(n.draw_flags[size_t(c)], c);
    const bool bd = api::draw_class_of(n.draw_flags[size_t(c)]) == int(api::DrawClass::kBackdoor);
    CHECK_EQ(bd, r == DrawRow::kBdfd1 || r == DrawRow::kBdfd2 || r == DrawRow::kBackdoorStraight);
  }
  // Clicked bucket rows equal the typed comparisons.
  FilterSet a, b;
  a = toggled_pick(a, "eq:75-", false);
  b.typed = "eq >= 75";
  CHECK(HandFilter::compile(a, {}).mask(n, 0) == HandFilter::compile(b, {}).mask(n, 0));
}

TEST(app_filter_suits) {
  // Row 0 = the high card's suit. Diamonds (1) only in row 0.
  FilterSet f = toggled_suit({}, 0, 1, false, 2);
  CHECK_EQ(f.suits.size(), size_t(1));
  CHECK_EQ(int(f.suits[0]), 2);
  const int ad = make_card(12, 1), kd = make_card(11, 1), ks = make_card(11, 3), as = make_card(12, 3),
            ah = make_card(12, 2);
  CHECK(suits_pass(f.suits, combo_index(ad, ks)));   // A♦K♠: the high card is a diamond
  CHECK(!suits_pass(f.suits, combo_index(as, kd)));  // A♠K♦: it is not
  CHECK(suits_pass(f.suits, combo_index(ad, ah)));   // A♦A♥: some assignment fits
  CHECK(!suits_pass(f.suits, combo_index(as, ah)));
  // Clicking the selected suit returns the row to any (no clause).
  FilterSet g = toggled_suit(f, 0, 1, false, 2);
  CHECK(g.suits.empty());
  CHECK(g.empty());
  // ⌘-click adds a suit; all four is any.
  FilterSet h = toggled_suit(f, 0, 3, true, 2);
  CHECK_EQ(int(h.suits[0]), 2 | 8);
  h = toggled_suit(h, 0, 0, true, 2);
  h = toggled_suit(h, 0, 2, true, 2);
  CHECK(h.suits.empty());
  // Suits are never part of the expression.
  CHECK(filter_expression(f).empty());
  const api::NodeView n = node_with_categories();
  const HandFilter hf = HandFilter::compile(f, {});
  CHECK(hf.active());
  CHECK(!hf.has_hand_clause());
  int pass = 0;
  for (int c = 0; c < kNumCombos; ++c) pass += suits_pass(f.suits, c);
  CHECK_EQ(count(hf.mask(n, 0)), pass);
}

TEST(app_filter_view_state_codec) {
  ViewState v;
  v.tab = Tab::kBrowser;
  v.filter = toggled_pick(v.filter, "made:top_pair", false);
  v.filter = toggled_pick(v.filter, "custom:a, b & c", true);
  v.filter = toggled_suit(v.filter, 1, 2, false, 2);
  const ViewState w = ViewState::decode(v.encode());
  CHECK(w.filter == v.filter);
  CHECK(w == v);
  ViewState t;
  t.filter.typed = "(eq > 75) && !\"TRASH\"";
  CHECK(ViewState::decode(t.encode()).filter == t.filter);
  // An unknown pick (a custom group since deleted) stays in the state but drops out of the expression.
  FilterSet u;
  u.picks = {{"custom:gone", false}, {"made:set", false}};
  CHECK_STR(picks_expression(u.picks), std::string("(set) && (\"gone\")"));
  CHECK(!HandFilter::compile(u, {}).error().empty());
  CHECK_STR(row_term("made:nope"), std::string());
  CHECK_STR(picks_expression({{"made:nope", false}, {"made:set", false}}), std::string("(set)"));
}

TEST(app_filter_custom_text) {
  const CustomParse p = parse_custom_groups("TRASH; (nothing) && (no_draw)\nnot trash; !\"TRASH\"\n\nset\n");
  CHECK(p.errors.empty());
  CHECK_EQ(p.groups.size(), size_t(3));
  CHECK_STR(p.groups[2].name, std::string("set"));
  CHECK_STR(custom_groups_text(p.groups), std::string("TRASH; (nothing) && (no_draw)\nnot trash; !\"TRASH\"\nset\n"));
  const CustomParse bad = parse_custom_groups("ok; set\nbroken; top_pair &&\n");
  CHECK_EQ(bad.errors.size(), size_t(1));
  CHECK(bad.errors[0].starts_with("line 2:"));
}
