// PL6's gs::api additions (hand_query.hpp): check_hand_filter's statuses and locations per variant, and the
// group keys. query_hands itself is tested engine-side (tests/test_plo_query.cpp).
#include <string>

#include "../test_framework.hpp"
#include "gpusolver/api/hand_query.hpp"

using namespace gs::api;

TEST(api_pl6_check_hand_filter) {
  const HandFilterCheck a = check_hand_filter("plo4", "AA**:$ds");
  CHECK(a.status.ok() && a.whole_pl2 && a.normalized == "AA**:$ds" && a.reads == 0 && a.diagnostics.empty());
  const HandFilterCheck b = check_hand_filter("plo5", "{AA***} && made:top_set && eq >= 40");
  CHECK(b.status.ok() && !b.whole_pl2 && b.reads == 3);
  CHECK(b.normalized == "{AA***} && made:top_set && eq >= 40");
  // PL2 offsets are positions in the whole text.
  const HandFilterCheck c = check_hand_filter("plo4", "top_set || {KK**,AKs}");
  CHECK(c.status.code == Code::kParseError && c.status.location == "17");
  CHECK(c.diagnostics.size() == 1 && c.diagnostics[0].offset == 17 && c.diagnostics[0].length == 3);
  // Variants.
  CHECK(check_hand_filter("nlhe", "AKs").status.code == Code::kInvalidArgument);
  const HandFilterCheck d = check_hand_filter("plo7", "AA");
  CHECK(d.status.code == Code::kInvalidArgument && d.status.location == "variant");
  CHECK(check_hand_filter("plo6", "").status.ok());
  // PLO6 rejects $r (pl2.md §2.2): the error passes through.
  CHECK(check_hand_filter("plo6", "$r").status.code == Code::kParseError);
}

TEST(api_pl6_group_keys) {
  const StringVec k = hand_group_keys();
  CHECK(k == StringVec({"pair", "high", "top2", "suits", "iso", "hand", "made", "draw", "iso_board", "top2s",
                        "flag", "eq", "ev", "eqq", "custom", "custom1", "bucket", "holds"}));
  HandTableQuery q;
  CHECK(q.limit == 200 && q.sort_key == "reach" && q.descending && q.seat == -1 && !q.flatten &&
        q.custom_groups.empty());
  HandTableRow r;
  CHECK(r.bucket == -1 && !r.leaf);
  HandTablePage p;
  CHECK(!p.overlapping);
  CHECK(uint32_t(HandTableField::kEqr) == 16u);
  CHECK(uint32_t(HandTableField::kBucket) == 32u);
}
