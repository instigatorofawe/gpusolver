// E14 API and spot_key v2 tests: gs::api/canon.hpp facade (canonicalize_board, board_index,
// board_from_index, board_class_count, flop_weights, flop_weight, board_texture, spot_key_v2)
// and gs::spot::spot_key_v2 invariants (isomorphism invariance with suit-specific range tokens,
// board stabilizer tie-breaking, engine-options exclusion, idempotence, and v1 preservation).
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/api/canon.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot_key_v2.hpp"
#include "test_spot_util.hpp"

using json = nlohmann::json;

namespace {

bool is_hex32(const std::string& s) {
  if (s.size() != 32) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

std::string read_source_file(const std::string& rel) {
  std::ifstream f(std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

gs::api::I32Vec cards_i32(const char* s) {
  const auto v = *gs::parse_cards(s);
  gs::api::I32Vec out;
  for (gs::Card c : v) out.push_back(int32_t(c));
  return out;
}

}  // namespace

TEST(api_canon_board_and_flop_weights) {
  using namespace gs::api;

  CHECK_EQ(board_class_count(3), uint64_t(1755));
  CHECK_EQ(board_class_count(3, BoardOrder::kOrderedStreets), uint64_t(1755));
  CHECK_EQ(board_class_count(4, BoardOrder::kUnordered), uint64_t(16432));
  CHECK_EQ(board_class_count(4, BoardOrder::kOrderedStreets), uint64_t(63193));
  CHECK_EQ(board_class_count(5, BoardOrder::kUnordered), uint64_t(134459));
  CHECK_EQ(board_class_count(5, BoardOrder::kOrderedStreets), uint64_t(2554656));
  CHECK_EQ(board_class_count(2), uint64_t(0));
  CHECK_EQ(board_class_count(6), uint64_t(0));

  // Isomorphic flops map to identical canonical form & index.
  const CanonicalBoard a = canonicalize_board(cards_i32("QsJh2h"));
  const CanonicalBoard b = canonicalize_board(cards_i32("QcJd2d"));
  const CanonicalBoard c = canonicalize_board(cards_i32("2sJsQh"));
  CHECK(a.status.ok() && b.status.ok() && c.status.ok());
  CHECK(a.canonical == b.canonical);
  CHECK(a.canonical == c.canonical);
  CHECK_EQ(a.index, b.index);
  CHECK_EQ(a.index, c.index);
  CHECK_EQ(a.multiplicity, uint32_t(12));

  // board_index matches canonicalize_board().index; board_from_index round-trips.
  const auto idx = board_index(cards_i32("QsJh2h"));
  CHECK(idx.has_value());
  CHECK_EQ(*idx, a.index);
  const CanonicalBoard rt = board_from_index(3, a.index);
  CHECK(rt.status.ok());
  CHECK(rt.canonical == a.canonical);
  CHECK_EQ(rt.multiplicity, a.multiplicity);

  // Flop weights table: 1,755 entries summing to 22,100.
  const FlopWeights fw = flop_weights();
  CHECK(fw.status.ok());
  CHECK_EQ(fw.weights.size(), size_t(kNumCanonicalFlops));
  int64_t sum = 0;
  for (int32_t i = 0; i < kNumCanonicalFlops; ++i) {
    CHECK_EQ(fw.weights[size_t(i)], flop_weight(i));
    sum += fw.weights[size_t(i)];
  }
  CHECK_EQ(sum, int64_t(kNumRawFlops));
  CHECK_EQ(flop_weight(-1), 0);
  CHECK_EQ(flop_weight(1755), 0);

  // Ordered vs unordered distinction on 4-card boards:
  // Ac7h2h|Ad vs 7h2hAd|Ac: same unordered [4], different ordered [3,1] (actually both have flop
  // 2-tone + turn A matching the singleton flop suit! Use Ac7c2h|7d vs 7c7d2h|Ac instead!).
  const I32Vec t1 = cards_i32("Ac7c2h7d");
  const I32Vec t2 = cards_i32("7c7d2hAc");
  const auto u1 = board_index(t1, BoardOrder::kUnordered);
  const auto u2 = board_index(t2, BoardOrder::kUnordered);
  const auto o1 = board_index(t1, BoardOrder::kOrderedStreets);
  const auto o2 = board_index(t2, BoardOrder::kOrderedStreets);
  CHECK(u1.has_value() && u2.has_value() && o1.has_value() && o2.has_value());
  CHECK_EQ(*u1, *u2);
  CHECK(*o1 != *o2);

  // Error handling (noexcept, specific status codes / nullopt).
  CHECK(canonicalize_board({0, 1}).status.code == Code::kInvalidArgument);
  CHECK(canonicalize_board({0, 0, 1}).status.code == Code::kInvalidArgument);
  CHECK(canonicalize_board({-1, 0, 1}).status.code == Code::kInvalidArgument);
  CHECK(canonicalize_board({0, 1, 52}).status.code == Code::kInvalidArgument);
  CHECK(!board_index({0, 1}).has_value());
  CHECK(!board_index({0, 0, 1}).has_value());
  CHECK(!board_index({-1, 0, 1}).has_value());
  CHECK(board_from_index(3, 1755).status.code == Code::kInvalidArgument);
  CHECK(board_from_index(2, 0).status.code == Code::kInvalidArgument);
}

TEST(api_canon_board_texture) {
  using namespace gs::api;

  const BoardTexture s3 = board_texture(cards_i32("QsJh2h"));
  CHECK(s3.status.ok());
  CHECK(s3.suitedness == Suitedness::kTwoTone);
  CHECK(s3.pairedness == Pairedness::kUnpaired);
  CHECK(s3.connectedness == Connectedness::kSemiConnected);
  CHECK(s3.high_card == HighCardClass::kQueenHigh);
  CHECK(s3.wetness == Wetness::kMedium);
  CHECK((s3.flags & kTexFlushDrawPossible) != 0);
  CHECK(!s3.tags.empty());

  // Suit-permuted board gives identical texture & tags.
  const BoardTexture s3p = board_texture(cards_i32("QcJd2d"));
  CHECK(s3p.status.ok());
  CHECK(s3p.suitedness == s3.suitedness && s3p.pairedness == s3.pairedness &&
        s3p.connectedness == s3.connectedness && s3p.high_card == s3.high_card &&
        s3p.wetness == s3.wetness && s3p.flags == s3.flags && s3p.tags == s3.tags);

  // Order-free board-set texture matches on a turn board and its canonical form (QsJh2h8d vs QdJc8h2c),
  // while board_transitions() captures street-ordered turn/river events separately.
  const I32Vec turn_raw = cards_i32("QsJh2h8d");
  const CanonicalBoard turn_can = canonicalize_board(turn_raw, BoardOrder::kUnordered);
  CHECK(turn_can.status.ok());
  const BoardTexture tt_raw = board_texture(turn_raw);
  const BoardTexture tt_can = board_texture(turn_can.canonical);
  CHECK(tt_raw.status.ok() && tt_can.status.ok());
  CHECK(tt_raw.flags == tt_can.flags && tt_raw.tags == tt_can.tags);

  const BoardTransitions tr_flop = board_transitions(cards_i32("QsJh2h"));
  CHECK(tr_flop.status.ok() && tr_flop.flags == 0 && tr_flop.tags.empty());
  const BoardTransitions tr_turn = board_transitions(turn_raw);
  CHECK(tr_turn.status.ok() && tr_turn.flags == 0 && tr_turn.tags.empty());
  const BoardTransitions tr_turn_fd = board_transitions(cards_i32("QsJh2h8s"));
  CHECK(tr_turn_fd.status.ok() && (tr_turn_fd.flags & kTransTurnAddsFlushDraw) != 0);
  const BoardTransitions tr_riv = board_transitions(cards_i32("QsJh2h8d5h"));
  CHECK(tr_riv.status.ok() && (tr_riv.flags & kTransRiverCompletesFlush) != 0);

  // Wheel river case through the facade (A-2-3-4-5 across the five cards).
  const BoardTexture wheel = board_texture(cards_i32("As2d3c4h5s"));
  CHECK(wheel.status.ok());
  CHECK((wheel.flags & kTexStraightOnBoard) != 0);
  CHECK((wheel.flags & kTexFourToStraight) != 0);
  CHECK(wheel.connectedness == Connectedness::kHighlyConnected);
  const CanonicalBoard wheel_can = canonicalize_board(cards_i32("As2d3c4h5s"));
  CHECK(wheel_can.status.ok());
  const BoardTexture wheel_c = board_texture(wheel_can.canonical);
  CHECK(wheel_c.status.ok() && wheel_c.flags == wheel.flags && wheel_c.tags == wheel.tags);

  // Error paths (check specific status codes).
  CHECK(board_texture({0, 1}).status.code == Code::kInvalidArgument);
  CHECK(board_texture({5, 5, 10}).status.code == Code::kInvalidArgument);
  CHECK(board_texture({0, 1, 99}).status.code == Code::kInvalidArgument);
  CHECK(board_transitions({0, 1}).status.code == Code::kInvalidArgument);
  CHECK(board_transitions({5, 5, 10}).status.code == Code::kInvalidArgument);
  CHECK(board_transitions({0, 1, 99}).status.code == Code::kInvalidArgument);
}

TEST(api_canon_spot_key_v2_isomorphism_and_v1_preserved) {
  using namespace gs::api;

  const std::string s3_doc_json = gs::test_spot::s3_spot_json();
  const json s3_spot = json::parse(s3_doc_json).at("spot");
  const std::string s3_json = s3_spot.dump();

  // Verify v1 pinned value is completely unchanged.
  const SpotCheck v1_s3 = check_spot(s3_json);
  CHECK(v1_s3.status.ok());
  CHECK(v1_s3.spot_key == "1:394a6d0198e185f18cfc5174502304f8");  // the bb 10 example spot (main 070aa06)

  // Basic v2 key format: "2:<32 lowercase hex>".
  const SpotKeyV2 k2_s3 = spot_key_v2(s3_json);
  CHECK(k2_s3.status.ok());
  CHECK(k2_s3.spot_key.rfind("2:", 0) == 0);
  CHECK(is_hex32(k2_s3.spot_key.substr(2)));
  CHECK_EQ(k2_s3.canonical_board.size(), size_t(3));
  const auto s3_bidx = board_index(cards_i32("QsJh2h"));
  CHECK(s3_bidx.has_value());
  CHECK_EQ(k2_s3.board_index, *s3_bidx);

  // Idempotence: feeding canonical_json back into spot_key_v2 yields identical key, json, and identity perm.
  const SpotKeyV2 k2_again = spot_key_v2(k2_s3.canonical_json);
  CHECK(k2_again.status.ok());
  CHECK(k2_again.spot_key == k2_s3.spot_key);
  CHECK(k2_again.canonical_json == k2_s3.canonical_json);
  CHECK(k2_again.canonical_board == k2_s3.canonical_board);
  CHECK((k2_again.suit_perm == std::array<uint8_t, 4>{0, 1, 2, 3}));

  // Isomorphic flop boards with standard (suit-symmetric) ranges: DIFFERENT v1, EQUAL v2.
  json s3_iso = s3_spot;
  s3_iso["start"]["board"] = "QcJd2d";
  const SpotCheck v1_iso = check_spot(s3_iso.dump());
  const SpotKeyV2 k2_iso = spot_key_v2(s3_iso.dump());
  CHECK(v1_iso.status.ok() && k2_iso.status.ok());
  CHECK(v1_iso.spot_key != v1_s3.spot_key);
  CHECK(k2_iso.spot_key == k2_s3.spot_key);
  CHECK(k2_iso.canonical_json == k2_s3.canonical_json);

  // Isomorphic spots with SUIT-SPECIFIC range tokens!
  // On QsJh2h: s = singleton (Q), h = 2-card suit (J, 2), c/d = unused.
  // Permute by s->c, h->d, c->h, d->s => board QcJd2d:
  //   AsKh:0.5 -> AcKd:0.5, Ah2c:0.25 -> Ad2h:0.25, KsKd:0.75 -> KcKs:0.75.
  json sp1 = s3_spot;
  sp1["start"]["board"] = "QsJh2h";
  sp1["ranges"]["BB"] = "AA,AsKh:0.5,Ah2c:0.25";
  sp1["ranges"]["BTN"] = "KK,KsKd:0.75,AhKh:0.4";

  json sp2 = sp1;
  sp2["start"]["board"] = "QcJd2d";
  sp2["ranges"]["BB"] = "AA,AcKd:0.5,Ad2h:0.25";
  sp2["ranges"]["BTN"] = "KK,KcKs:0.75,AdKd:0.4";

  const SpotCheck v1_sp1 = check_spot(sp1.dump());
  const SpotCheck v1_sp2 = check_spot(sp2.dump());
  const SpotKeyV2 k2_sp1 = spot_key_v2(sp1.dump());
  const SpotKeyV2 k2_sp2 = spot_key_v2(sp2.dump());
  CHECK(v1_sp1.status.ok() && v1_sp2.status.ok());
  CHECK(k2_sp1.status.ok() && k2_sp2.status.ok());
  CHECK(v1_sp1.spot_key != v1_sp2.spot_key);
  CHECK(k2_sp1.spot_key == k2_sp2.spot_key);

  // Non-isomorphic suit-specific range: swap suits of AsKh -> AhKs (Ace now on 2-card suit instead of 1-card suit).
  json sp_noniso = sp1;
  sp_noniso["ranges"]["BB"] = "AA,AhKs:0.5,Ah2c:0.25";
  const SpotKeyV2 k2_noniso = spot_key_v2(sp_noniso.dump());
  CHECK(k2_noniso.status.ok());
  CHECK(k2_noniso.spot_key != k2_sp1.spot_key);

  // Symmetric board (monotone QsJs2s, |stabilizer| = 6) with suit-specific off-board combos!
  // Off-board suits {c, d, h} are interchangeable:
  //   (QsJs2s, AsKh:0.5), (QsJs2s, AsKd:0.5), (QcJc2c, AcKs:0.5) are ALL suit-isomorphic!
  json mono1 = s3_spot;
  mono1["start"]["board"] = "QsJs2s";
  mono1["ranges"]["BB"] = "AA,AsKh:0.5";
  mono1["ranges"]["BTN"] = "KK,AhKh:0.3";

  json mono2 = mono1;
  mono2["ranges"]["BB"] = "AA,AsKd:0.5";
  mono2["ranges"]["BTN"] = "KK,AdKd:0.3";

  json mono3 = mono1;
  mono3["start"]["board"] = "QcJc2c";
  mono3["ranges"]["BB"] = "AA,AcKs:0.5";
  mono3["ranges"]["BTN"] = "KK,AsKs:0.3";

  // Non-isomorphic on same monotone board: BTN's suited combo uses a DIFFERENT off-board suit from BB's K!
  json mono_diff = mono1;
  mono_diff["ranges"]["BB"] = "AA,AsKh:0.5";
  mono_diff["ranges"]["BTN"] = "KK,AdKd:0.3";  // h != d!

  const SpotKeyV2 km1 = spot_key_v2(mono1.dump());
  const SpotKeyV2 km2 = spot_key_v2(mono2.dump());
  const SpotKeyV2 km3 = spot_key_v2(mono3.dump());
  const SpotKeyV2 kmd = spot_key_v2(mono_diff.dump());
  CHECK(km1.status.ok() && km2.status.ok() && km3.status.ok() && kmd.status.ok());
  CHECK(check_spot(mono1.dump()).spot_key != check_spot(mono2.dump()).spot_key);
  CHECK(km1.spot_key == km2.spot_key);
  CHECK(km1.spot_key == km3.spot_key);
  CHECK(km1.spot_key != kmd.spot_key);

  // Paired rainbow flop (AsAh2c, |stabilizer| = 2: s <-> h):
  // (AsAh2c, Ks2s:0.5) is isomorphic to (AsAh2c, Kh2h:0.5) and (AcAd2h, Kc2c:0.5)!
  json pair1 = s3_spot;
  pair1["start"]["board"] = "AsAh2c";
  pair1["ranges"]["BB"] = "QQ,Ks2s:0.5";
  json pair2 = pair1;
  pair2["ranges"]["BB"] = "QQ,Kh2h:0.5";
  json pair3 = pair1;
  pair3["start"]["board"] = "AcAd2h";
  pair3["ranges"]["BB"] = "QQ,Kc2c:0.5";
  CHECK(spot_key_v2(pair1.dump()).spot_key == spot_key_v2(pair2.dump()).spot_key);
  CHECK(spot_key_v2(pair1.dump()).spot_key == spot_key_v2(pair3.dump()).spot_key);

  // Turn-root and river-root spots: suit permutations AND card reorderings within the root board.
  json turn1 = s3_spot;
  turn1["start"]["street"] = "turn";
  turn1["start"]["board"] = "QsJh2h8d";
  turn1["ranges"]["BB"] = "AA,As8s:0.6";
  json turn2 = turn1;
  turn2["start"]["board"] = "8sQcJd2d";  // suit perm (s->c, h->d, d->s, c->h) AND card reordered!
  turn2["ranges"]["BB"] = "AA,Ac8c:0.6";
  CHECK(check_spot(turn1.dump()).spot_key != check_spot(turn2.dump()).spot_key);
  CHECK(spot_key_v2(turn1.dump()).spot_key == spot_key_v2(turn2.dump()).spot_key);

  json riv1 = s3_spot;
  riv1["start"]["street"] = "river";
  riv1["start"]["board"] = "QsJh2h8d4c";
  riv1["ranges"]["BB"] = "AA,As4s:0.5";
  json riv2 = riv1;
  riv2["start"]["board"] = "4h8sQcJd2d";
  riv2["ranges"]["BB"] = "AA,Ac4c:0.5";
  CHECK(check_spot(riv1.dump()).spot_key != check_spot(riv2.dump()).spot_key);
  CHECK(spot_key_v2(riv1.dump()).spot_key == spot_key_v2(riv2.dump()).spot_key);

  // Non-isomorphic spots (different board texture or different pot) differ.
  json rainbow = s3_spot;
  rainbow["start"]["board"] = "QsJh2d";
  CHECK(spot_key_v2(rainbow.dump()).spot_key != k2_s3.spot_key);

  json diff_pot = s3_spot;
  diff_pot["start"]["pot"] = 60;
  CHECK(spot_key_v2(diff_pot.dump()).spot_key != k2_s3.spot_key);

  // Player order invariance in v2 (OOP first, IP second) while v1 preserves input order.
  json swapped = s3_spot;
  std::swap(swapped["players"][0], swapped["players"][1]);
  if (swapped["start"].contains("in_hand") && swapped["start"]["in_hand"].size() == 2) {
    std::swap(swapped["start"]["in_hand"][0], swapped["start"]["in_hand"][1]);
  }
  for (const char* st_name : {"flop", "turn", "river"}) {
    if (swapped["tree"]["sizes"].contains(st_name) && swapped["tree"]["sizes"][st_name].size() == 2) {
      std::swap(swapped["tree"]["sizes"][st_name][0], swapped["tree"]["sizes"][st_name][1]);
    }
  }
  const SpotCheck v1_swapped = check_spot(swapped.dump());
  const SpotKeyV2 k2_swapped = spot_key_v2(swapped.dump());
  CHECK(v1_swapped.status.ok() && k2_swapped.status.ok());
  CHECK(v1_swapped.spot_key != v1_s3.spot_key);  // v1 untouched!
  CHECK(k2_swapped.spot_key == k2_s3.spot_key);
  CHECK(k2_swapped.canonical_json == k2_s3.canonical_json);
  const json k2_parsed = json::parse(k2_swapped.canonical_json);
  CHECK(k2_parsed["players"][0]["role"] == "OOP");
  CHECK(k2_parsed["players"][1]["role"] == "IP");
  CHECK(k2_parsed["start"]["in_hand"][0] == k2_parsed["players"][0]["id"]);
  CHECK(k2_parsed["tree"]["sizes"]["flop"][0]["seat"] == k2_parsed["players"][0]["id"]);

  // Dead combos stripped before hashing: AA vs AhAd,AhAc,AdAc on AsKd2c give identical v2 key
  // (and v1 stays untouched/different).
  json dead1 = s3_spot;
  dead1["start"]["board"] = "AsKd2c";
  dead1["ranges"]["BB"] = "AA";
  dead1["ranges"]["BTN"] = "KK,AsQs:0.5";  // AsQs is dead on AsKd2c; only KcKh,KcKs,KhKs live in KK

  json dead2 = dead1;
  dead2["ranges"]["BB"] = "AhAd,AhAc,AdAc";
  dead2["ranges"]["BTN"] = "KcKh,KcKs,KhKs";

  const SpotCheck v1_dead1 = check_spot(dead1.dump());
  const SpotCheck v1_dead2 = check_spot(dead2.dump());
  const SpotKeyV2 k2_dead1 = spot_key_v2(dead1.dump());
  const SpotKeyV2 k2_dead2 = spot_key_v2(dead2.dump());
  CHECK(v1_dead1.status.ok() && v1_dead2.status.ok());
  CHECK(k2_dead1.status.ok() && k2_dead2.status.ok());
  CHECK(v1_dead1.spot_key != v1_dead2.spot_key);  // v1 untouched!
  CHECK(k2_dead1.spot_key == k2_dead2.spot_key);
  CHECK(k2_dead1.canonical_json == k2_dead2.canonical_json);
  // Idempotent after dead-combo stripping as well.
  const SpotKeyV2 k2_dead_rt = spot_key_v2(k2_dead1.canonical_json);
  CHECK(k2_dead_rt.status.ok() && k2_dead_rt.spot_key == k2_dead1.spot_key &&
        k2_dead_rt.canonical_json == k2_dead1.canonical_json &&
        (k2_dead_rt.suit_perm == std::array<uint8_t, 4>{0, 1, 2, 3}));

  // Dead combos on a symmetric board (monotone AsKs2s) cannot bias stabilizer tie-breaking either.
  json dead_mono1 = s3_spot;
  dead_mono1["start"]["board"] = "AsKs2s";
  dead_mono1["ranges"]["BB"] = "QQ,AsKh:0.5";  // AsKh is dead!
  dead_mono1["ranges"]["BTN"] = "JJ,Ks2c:0.4";  // Ks2c is dead!
  json dead_mono2 = dead_mono1;
  dead_mono2["ranges"]["BB"] = "QQ";
  dead_mono2["ranges"]["BTN"] = "JJ";
  CHECK(spot_key_v2(dead_mono1.dump()).spot_key == spot_key_v2(dead_mono2.dump()).spot_key);

  // Engine options excluded (gs.spotdoc/1 envelope): changing engine block never changes v2 key!
  const std::string doc_text = read_source_file("schemas/examples/S3_QsJh2h.ispot");
  json doc = json::parse(doc_text);
  const SpotKeyV2 k2_doc = spot_key_v2(doc.dump());
  CHECK(k2_doc.status.ok());
  CHECK(k2_doc.spot_key == k2_s3.spot_key);
  doc["engine"]["options"]["backend"] = "cpu";
  doc["engine"]["options"]["isomorphism"] = false;
  doc["engine"]["threads"] = 1;
  CHECK(spot_key_v2(doc.dump()).spot_key == k2_s3.spot_key);

  // Error cases: malformed JSON, invalid spot, duplicate board card -> kInvalidArgument, empty key.
  const SpotKeyV2 bad1 = spot_key_v2("{not json");
  CHECK(bad1.status.code == Code::kInvalidArgument && bad1.spot_key.empty());
  const SpotKeyV2 bad2 = spot_key_v2("{}");
  CHECK(bad2.status.code == Code::kInvalidArgument && bad2.spot_key.empty() &&
        bad2.status.location == "/schema");
  json dup = s3_spot;
  dup["start"]["board"] = "QsQs2h";
  const SpotKeyV2 bad3 = spot_key_v2(dup.dump());
  CHECK(bad3.status.code == Code::kInvalidArgument && bad3.spot_key.empty() &&
        bad3.status.location == "/start/board");
}
