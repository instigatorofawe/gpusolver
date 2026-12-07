// E5: the live HU backend (HuBackend) answers its queries through src/nav's Navigator (E3) with E2's values
// plugged in through nav::ValueSource::fill:
// - a path through an isomorphic card resolves to the solved instance; its strategy, reach and values are
//   the solved instance's with the 1326 arrays relabelled (display suits), exactly as fill_values() with the
//   suit permutation gives them;
// - Pio ids and isolver:// links resolve like canonical paths; navigate == line + node (one walk);
// - error codes and locations follow nodeview.md §8; chance views carry the representatives;
// - EQR fields appear wherever EV and equity are both filled.
#include <cmath>
#include <memory>
#include <string>

#include "../test_framework.hpp"
#include "gpusolver/combos.hpp"
#include "session/hu_backend.hpp"

using namespace gs;
using session::HuBackend;

namespace {

// Flop QsJh2h: clubs and diamonds are interchangeable, so one of 8c / 8d on the turn is solved through the
// other (the same spot as test_hu_backend.cpp's kFlopSpot).
const char* kFlop =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

std::unique_ptr<HuBackend> built(int iterations) {
  auto b = std::make_unique<HuBackend>();
  session::BuildRequest req;
  req.spot_json = kFlop;
  req.options.threads = 2;
  req.options.engine_json = R"({"backend":"cpu","isomorphism":true})";
  b->build(req, [](const std::string&) {}, [](const std::string&) {});
  if (iterations > 0) b->iterate(uint32_t(iterations));
  return b;
}

constexpr uint32_t kAll = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity |
                          api::kMatchups;

}  // namespace

TEST(api_hu_nav_isomorphic_card_resolves) {
  auto b = built(30);
  b->value_pass();
  const std::string solved = b->solver().find("X/X/D8c") ? "X/X/D8c" : "X/X/D8d";
  const std::string other = solved == "X/X/D8c" ? "X/X/D8d" : "X/X/D8c";
  CHECK(!b->solver().find(other));  // the E1 interim resolver answered kNotFound here

  const session::PathResolution r = b->resolve(other);
  CHECK(r.status.ok());
  CHECK(r.display_path == other);
  CHECK(r.resolved_path == solved);
  const std::array<uint8_t, 4> swap_cd = {1, 0, 2, 3};
  CHECK(r.suit_perm == swap_cd);

  api::NodeQuery q;
  q.path = other;
  q.fields = kAll;
  const api::NodeView v = b->node(q);
  CHECK(v.status.ok());
  CHECK(v.header.path == other);
  CHECK(v.resolved_path == solved);
  CHECK_EQ(v.header.board.size(), size_t(4));
  CHECK_EQ(v.header.board.back(), int32_t(*parse_card(other.substr(other.size() - 2))));
  CHECK(v.header.pio_id == "r:0:c:c:" + other.substr(other.size() - 2));
  CHECK_EQ(v.iteration, 30u);
  CHECK_EQ(v.values_iteration, 30u);
  CHECK(!v.values_stale);

  // The solved instance read directly, and the same instance read through the swap (E2's own relabelling).
  q.path = solved;
  const api::NodeView s = b->node(q);
  CHECK(s.status.ok());
  api::NodeView swapped;
  b->fill_values(*b->solver().find(solved), kAll & ~uint32_t(api::kStrategy | api::kReach), false, swapped, swap_cd);
  const size_t C = size_t(api::kNumCombos), k = v.header.actions.size();
  CHECK_EQ(k, s.header.actions.size());
  CHECK_EQ(v.ev.size(), 2 * C);
  CHECK_EQ(v.matchups.size(), 2 * C);
  CHECK_EQ(v.action_ev.size(), k * C);
  for (int seat = 0; seat < 2; ++seat)
    for (size_t d = 0; d < C; ++d) {
      const size_t c = size_t(seat) * C + d;
      const size_t e = size_t(seat) * C + size_t(combo_index(permute_suit(combo_hole(int(d)), swap_cd)));
      // Reach and matchups are computed from the display combo's own reach along the display path (E2b), so on
      // the flop the c / d mirror combos agree with the solved instance up to float rounding (while matchups x
      // reach agrees exactly with action_freq_real).
      CHECK(v.present[c] == s.present[e]);
      CHECK_NEAR(v.reach[c], s.reach[e], 5e-3);  // measured: <= 6e-4 at 30 iterations
      CHECK(v.ev[c] == swapped.ev[c]);
      CHECK(v.ev[c] == s.ev[e]);
      CHECK(v.equity[c] == s.equity[e]);
      CHECK_NEAR(v.matchups[c], s.matchups[e], 1e-2);
      if (seat == 0)
        for (size_t a = 0; a < k; ++a) {
          CHECK(v.strategy[a * C + d] == s.strategy[a * C + (e - size_t(seat) * C)]);
          CHECK(v.action_ev[a * C + d] == s.action_ev[a * C + (e - size_t(seat) * C)]);
        }
    }
  for (int seat = 0; seat < 2; ++seat) {
    CHECK(v.seat_ev[size_t(seat)] == s.seat_ev[size_t(seat)]);
    CHECK(v.seat_equity[size_t(seat)] == s.seat_equity[size_t(seat)]);
    CHECK_NEAR(v.seat_combos[size_t(seat)], s.seat_combos[size_t(seat)], 1e-2);
  }
  for (size_t a = 0; a < k; ++a) {
    CHECK_NEAR(v.action_freq[a], s.action_freq[a], 1e-4);
    CHECK(v.action_ev_avg[a] == s.action_ev_avg[a]);
  }
  // The EV identity at the node through the card: seat EVs sum to the pot.
  CHECK_NEAR(v.seat_ev[0] + v.seat_ev[1], double(v.header.pot), 1e-3);
}

TEST(api_hu_nav_pio_ids_links_and_navigate) {
  auto b = built(10);
  api::NodeQuery q;
  q.fields = api::kStrategy | api::kReach;
  // The OOP bet of 20 (50% of 40) at the root.
  q.path = "B20";
  const api::NodeView canon = b->node(q);
  CHECK(canon.status.ok());
  CHECK(canon.header.pio_id == "r:0:b20");
  for (const char* form : {"r:0:b20", "b20", "isolver://open?path=B20"}) {
    q.path = form;
    const api::NodeView v = b->node(q);
    CHECK(v.status.ok());
    CHECK(v.header.path == "B20");
    CHECK(v.strategy == canon.strategy);
  }
  api::Status st;
  CHECK(b->canonical_path("r:0:c:c:8d", st) == "X/X/D8d");
  CHECK(st.ok());

  // navigate == line + node, with the line's frequencies and taken actions.
  q.path = "X/X/D8d/X";
  q.with_line = true;
  q.fields = api::kStrategy | api::kReach | api::kEquity;
  const api::NavResult nr = b->navigate(q);
  CHECK(nr.status.ok());
  const api::LineResult lr = b->line(q.path);
  const api::NodeView nv = b->node(q);
  CHECK(lr.status.ok());
  CHECK_EQ(nr.line.size(), size_t(5));  // -, X, X (chance), D8d, X
  CHECK_EQ(nr.line.size(), lr.nodes.size());
  for (size_t i = 0; i < nr.line.size(); ++i) {
    CHECK(nr.line[i].path == lr.nodes[i].path);
    CHECK(nr.line[i].taken == lr.nodes[i].taken);
    CHECK(nr.line[i].action_freq == lr.nodes[i].action_freq);
  }
  CHECK(nr.line[2].kind == api::NodeKind::kChance);
  CHECK_EQ(nr.line[2].taken, -1);
  CHECK_EQ(nr.line[0].taken, 0);  // check
  CHECK(!nr.line[0].action_freq.empty());
  CHECK(nr.node.strategy == nv.strategy);
  CHECK(nr.node.equity == nv.equity);
  CHECK_EQ(nr.node.header.actor, 1);
}

TEST(api_hu_nav_errors_chance_and_eqr) {
  auto b = built(10);
  api::NodeQuery q;
  q.fields = api::kStrategy;
  q.path = "X/B999";
  api::NodeView v = b->node(q);
  CHECK(v.status.code == api::Code::kNotFound);
  CHECK(v.status.location == "B999");
  q.path = "X//X";
  v = b->node(q);
  CHECK(v.status.code == api::Code::kInvalidArgument);
  q.path = "X/X/DQs";  // a board card
  v = b->node(q);
  CHECK(v.status.code == api::Code::kNotFound);

  const api::ChanceView cv = b->chance("X/X");
  CHECK(cv.status.ok());
  CHECK(cv.street == api::Street::kTurn);
  CHECK_EQ(cv.cards.size(), size_t(52));
  int dead = 0, iso = 0;
  for (const auto& c : cv.cards) {
    dead += c.state == api::CardState::kDead;
    if (c.state == api::CardState::kIsomorphic) {
      ++iso;
      CHECK(c.representative >= 0 && c.representative != c.card);
      CHECK_EQ(c.representative / 4, c.card / 4);  // same rank, the other minor suit
    }
  }
  CHECK_EQ(dead, 3);
  CHECK(iso > 0);
  CHECK(b->chance("-").status.code == api::Code::kInvalidArgument);

  // EQR: per hand ev / (equity x pot) and per seat, once a value pass exists.
  b->value_pass();
  q.path = "-";
  q.fields = api::kValues | api::kEquity | api::kReach;
  v = b->node(q);
  CHECK(v.status.ok());
  CHECK_EQ(v.eqr.size(), size_t(2 * api::kNumCombos));
  CHECK_EQ(v.seat_eqr.size(), size_t(2));
  for (int s = 0; s < 2; ++s)
    CHECK_NEAR(v.seat_eqr[size_t(s)], v.seat_ev[size_t(s)] / (v.seat_equity[size_t(s)] * double(v.header.pot)), 1e-9);
  for (size_t c = 0; c < v.eqr.size(); ++c)
    if (v.present[c] && v.equity[c] > 0) CHECK_NEAR(v.eqr[c], v.ev[c] / (v.equity[c] * double(v.header.pot)), 1e-4);
  // Not asked for equity: no EQR (EV alone).
  q.fields = api::kValues;
  v = b->node(q);
  CHECK(v.eqr.empty() && v.seat_eqr.empty());
  CHECK_EQ(v.seat_ev.size(), size_t(2));
}
