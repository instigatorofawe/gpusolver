// PL2's gs::api additions (poker.hpp: parse_hand_range, count_hands, equity, equity_mc; types.hpp: HandSpace):
// the facade's statuses, locations and arrays over gs_poker's plo_range / plo_equity (tested there in depth).
#include <cmath>
#include <string>

#include "../test_framework.hpp"
#include "gpusolver/api/poker.hpp"

using namespace gs::api;

TEST(api_plo_parse_hand_range) {
  const HandRangeParse r = parse_hand_range("plo4", "AA**!AAA*:$ds");
  CHECK(r.status.ok());
  CHECK(r.space.variant == "plo4" && r.space.cards == 4 && r.space.count == 270725u && r.space.order == "colex");
  CHECK_EQ(r.weights.size(), size_t(270725));
  CHECK(r.hands.empty());
  CHECK_EQ(r.hands_matched, uint64_t(864));
  CHECK_NEAR(r.hands_weighted, 864.0, 1e-9);
  CHECK(r.normalized == "AA**!AAA*:$ds");
  size_t nz = 0;
  for (float w : r.weights) nz += w > 0;
  CHECK_EQ(nz, size_t(864));
  // PLO5: sparse, ascending indices.
  const HandRangeParse r5 = parse_hand_range("plo5", "AAAK*@50");
  CHECK(r5.status.ok());
  CHECK_EQ(r5.space.count, 2598960u);
  CHECK_EQ(r5.hands.size(), size_t(4 * 4 * 44 + 4 * 6 + 4));  // AAA+K+other, AAA+KK, AAAA+K
  CHECK_EQ(r5.weights.size(), r5.hands.size());
  CHECK_NEAR(r5.hands_weighted, 0.5 * 732, 1e-6);
  bool ascending = true;
  for (size_t i = 1; i < r5.hands.size(); ++i) ascending = ascending && r5.hands[i - 1] < r5.hands[i];
  CHECK(ascending);
  // Errors: the byte offset in location and in the diagnostic.
  const HandRangeParse bad = parse_hand_range("plo4", "AA**,AKs");
  CHECK(bad.status.code == Code::kParseError);
  CHECK(bad.status.location == "5");
  CHECK_EQ(bad.diagnostics.size(), size_t(1));
  CHECK(bad.diagnostics[0].severity == 2 && bad.diagnostics[0].offset == 5 && bad.diagnostics[0].length == 3);
  CHECK(bad.weights.empty());
  const HandRangeParse empty = parse_hand_range("plo4", "AAAA!AAAA");
  CHECK(empty.status.code == Code::kParseError);
  CHECK(empty.weights.empty());
  CHECK(parse_hand_range("nlhe", "AA").status.code == Code::kInvalidArgument);
  CHECK(parse_hand_range("plo7", "AA").status.code == Code::kInvalidArgument);
  // Five cards is an error; a weight below 1 only a warning, which keeps the status ok.
  const HandRangeParse warn = parse_hand_range("plo4", "AA**,AAAAA@50");
  CHECK(warn.status.code == Code::kParseError);
  const HandRangeParse w2 = parse_hand_range("plo4", "AA**@0.5");
  CHECK(w2.status.ok());
  CHECK_EQ(w2.diagnostics.size(), size_t(1));
  CHECK(w2.diagnostics[0].severity == 1);
}

TEST(api_plo_count_hands) {
  const HandCount c = count_hands("plo4", "AA**:$ds");
  CHECK(c.status.ok());
  CHECK_EQ(c.hands, uint64_t(864));
  CHECK(c.normalized == "AA**:$ds");
  const HandCount c6 = count_hands("plo6", "AA****");
  CHECK(c6.status.ok());
  CHECK_EQ(c6.hands, uint64_t(6 * 194580 + 4 * 17296 + 1128));
  const HandCount top = count_hands("plo4", "1%");
  CHECK(top.status.ok());
  CHECK(top.hands > 2000 && top.hands <= 2707);
  CHECK(top.normalized == "1%plo4_eq_v1");
  const HandCount none = count_hands("plo4", "AAAA:KKKK");
  CHECK(none.status.ok());
  CHECK_EQ(none.hands, uint64_t(0));
  CHECK(!none.diagnostics.empty() && none.diagnostics.back().severity == 2);
  const HandCount bad = count_hands("plo4", "(AA");
  CHECK(bad.status.code == Code::kParseError && bad.status.location == "0");
}

TEST(api_plo_equity) {
  const HandEquity e = equity("plo4", {"AsAhKsKh", "9c8d7c6d"}, {});
  CHECK(e.status.ok());
  CHECK(e.exact);
  CHECK_EQ(e.boards, uint64_t(1086008));
  CHECK_EQ(e.denominator, uint64_t(2172016));
  CHECK_EQ(e.share[0], uint64_t(1304560));
  CHECK_EQ(e.share[0] + e.share[1], e.denominator);
  CHECK_NEAR(e.equity[0], 1304560.0 / 2172016.0, 1e-12);
  CHECK(e.se[0] == 0);
  // Hold'em, a flop (Kc9h4c = cards 4*11+0, 4*7+2, 4*2+0).
  const HandEquity h = equity("nlhe", {"AsAh", "KdKc"}, {4 * 2 + 0, 4 * 3 + 0, 4 * 4 + 0});
  CHECK(h.status.ok());
  CHECK_EQ(h.boards, uint64_t(990));
  // Errors with locations.
  const HandEquity clash = equity("plo4", {"AsAhKsKh", "9c8d7c6d"}, {4 * 11 + 3});
  CHECK(clash.status.code == Code::kInvalidArgument && clash.status.location == "hands/0");
  const HandEquity three = equity("plo4", {"AsAhKsKh", "9c8d7c"}, {});
  CHECK(three.status.code == Code::kInvalidArgument && three.status.location == "hands/1");
  CHECK(equity("plo4", {"AsAhKsKh"}, {}).status.code == Code::kInvalidArgument);
  CHECK(equity("plo4", {"AsAhKsKh", "9c8d7c6d"}, {0, 0, 1}).status.location == "board");
}

TEST(api_plo_equity_mc) {
  const HandEquity m1 = equity_mc("plo4", {"AA**:$ds", "15%"}, {}, 20000, 7, 1);
  const HandEquity m3 = equity_mc("plo4", {"AA**:$ds", "15%"}, {}, 20000, 7, 3);
  CHECK(m1.status.ok() && m3.status.ok());
  CHECK(!m1.exact);
  CHECK_EQ(m1.boards, uint64_t(20000));
  CHECK(m1.attempts >= m1.boards);
  CHECK(m1.equity == m3.equity);  // independent of the thread count
  CHECK_NEAR(m1.equity[0] + m1.equity[1], 1.0, 1e-9);
  CHECK(m1.se[0] > 0 && m1.se[0] < 0.01);
  // A hand against a random hand ("*"): near the exact value's neighbourhood, as a sanity check.
  const HandEquity hr = equity_mc("plo4", {"AsAhKsKh", "*"}, {}, 50000, 1, 0);
  CHECK(hr.status.ok());
  CHECK(hr.equity[0] > 0.68 && hr.equity[0] < 0.74);
  // Hold'em ranges in hold'em syntax.
  const HandEquity nl = equity_mc("nlhe", {"QQ+", "AKs"}, {}, 20000, 1, 2);
  CHECK(nl.status.ok());
  CHECK(nl.equity[0] > 0.6 && nl.equity[0] < 0.7);
  const HandEquity nr = equity_mc("nlhe", {"AsAh", "*"}, {}, 20000, 1, 2);  // AA vs a random hand: about 85%
  CHECK(nr.status.ok());
  CHECK(nr.equity[0] > 0.83 && nr.equity[0] < 0.87);
  const HandEquity bad = equity_mc("plo4", {"AA**", "AKs"}, {}, 1000, 1, 1);
  CHECK(bad.status.code == Code::kParseError && bad.status.location == "ranges/1");
  // Ranges that cannot be dealt together.
  const HandEquity clash = equity_mc("plo4", {"AsAhKsKh", "AsKdQdJd"}, {}, 1000, 1, 1);
  CHECK(clash.status.code == Code::kInvalidArgument && clash.status.location == "ranges");
  CHECK(clash.status.message.find("cannot be dealt together") != std::string::npos);
  // PLO6: a hand and "*" (or any spelling of every hand at weight 1) need no 20.4 M-hand list.
  const HandEquity p6 = equity_mc("plo6", {"AsAhKsKhQsQh", "*"}, {}, 4000, 3, 2);
  CHECK(p6.status.ok());
  CHECK_EQ(p6.boards, uint64_t(4000));
  const HandEquity p6b = equity_mc("plo6", {"AsAhKsKhQsQh", "( ** )"}, {}, 4000, 3, 2);
  CHECK(p6b.status.ok() && p6b.equity == p6.equity);
  CHECK(equity_mc("plo4", {"AA**", "KK**"}, {}, 0, 1, 1).status.code == Code::kInvalidArgument);
}

TEST(api_plo_hand_text) {
  const HandText a = hand_index("plo4", "KsAhKhAs");
  CHECK(a.status.ok());
  CHECK(a.text == "AsAhKsKh");
  const HandText b = hand_text("plo4", a.index);
  CHECK(b.status.ok() && b.text == "AsAhKsKh" && b.index == a.index);
  CHECK(hand_text("plo4", 0).text == "2s2h2d2c");       // colex 0: cards 0..3
  CHECK(hand_text("plo4", 270724).text == "AsAhAdAc");  // the last hand
  CHECK(hand_text("plo4", 270725).status.code == Code::kInvalidArgument);
  CHECK(hand_index("plo5", "AsAhKsKh").status.code == Code::kInvalidArgument);
  CHECK(hand_index("nlhe", "AsKs").status.ok());
  CHECK(hand_text("plo6", 20358519).text == "AsAhAdAcKsKh");
}
