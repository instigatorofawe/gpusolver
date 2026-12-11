// PL6 (docs/design/pl6.md §3.4-§3.5): FilterSet::hand_expr for hold'em (ANDed range text) and the PLO filter
// text for query_hands; hold'em behaviour and view-state strings unchanged when hand_expr is empty.
#include <string>

#include "app/deep_link.hpp"
#include "app/filter_set.hpp"
#include "app/hand_math.hpp"
#include "app/view_state.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

#define CHECK_STR(a, b)                                                                                    \
  do {                                                                                                     \
    const std::string gs_a_ = (a), gs_b_ = (b);                                                            \
    if (gs_a_ != gs_b_)                                                                                    \
      ::gs::test::report(__FILE__, __LINE__, "CHECK_STR(" #a "): \"" + gs_a_ + "\" vs \"" + gs_b_ + "\""); \
  } while (0)

namespace {

int count(const std::vector<uint8_t>& m) {
  int k = 0;
  for (const uint8_t x : m) k += x != 0;
  return k;
}

}  // namespace

TEST(app_pl6_filter_holdem_unchanged) {
  // Empty hand_expr: the same compiled filter, the same view-state text as before PL6.
  FilterSet f;
  CHECK(f.empty());
  f.typed = "A";
  const api::NodeView n;  // no categories needed for rank terms
  const HandFilter a = HandFilter::compile(f, {});
  CHECK(a.error().empty() && a.has_hand_clause());
  CHECK_EQ(count(a.mask(n, 0)), 6 + 4 * 4 * 12);  // pairs of aces plus ace-x
  ViewState v;
  v.tab = Tab::kBrowser;
  v.filter = f;
  CHECK_STR(v.encode(), std::string("tab=browser&mode=strategy&grid=actor&units=chips&expr=A"));
  CHECK(ViewState::decode(v.encode()) == v);
}

TEST(app_pl6_filter_holdem_hand_expr) {
  FilterSet f;
  f.hand_expr = "KK+,AKs";
  CHECK(!f.empty());
  const api::NodeView n;
  // Alone: the range's combos.
  HandFilter h = HandFilter::compile(f, {});
  CHECK(h.error().empty() && h.has_hand_clause() && h.active());
  CHECK_EQ(count(h.mask(n, 0)), 6 + 6 + 4);
  // ANDed with the typed expression: hands with an ace among KK+, AKs.
  f.typed = "A";
  h = HandFilter::compile(f, {});
  CHECK_EQ(count(h.mask(n, 0)), 6 + 4);
  CHECK_STR(h.expression(), std::string("A"));  // the field's text stays the typed text
  // An invalid hand_expr is the filter's error; its clause is left out.
  f.hand_expr = "AKx";
  h = HandFilter::compile(f, {});
  CHECK(h.error().rfind("hand filter: ", 0) == 0);
  CHECK_EQ(count(h.mask(n, 0)), 6 + 4 * 4 * 12);
  // The typed error wins when both are wrong.
  f.typed = "foo";
  h = HandFilter::compile(f, {});
  CHECK(h.error().find("foo") != std::string::npos);
  // View state: written only when set, read back.
  ViewState v;
  v.filter.hand_expr = "AA, KK & more";
  const std::string s = v.encode();
  CHECK(s.find("&hand=") != std::string::npos);
  CHECK(ViewState::decode(s).filter == v.filter);
  CHECK(ViewState::decode(s) == v);
  CHECK(ViewState().encode().find("hand=") == std::string::npos);
}

TEST(app_pl6_filter_plo_text) {
  FilterSet f;
  // Whole-box PL2.
  f.typed = " AA**:$ds ";
  PloFilterText t = plo_filter_text(f, "plo4");
  CHECK(t.error.empty() && t.whole_pl2);
  CHECK_STR(t.text, std::string("AA**:$ds"));
  // The outer grammar with a braced PL2 term, normalized.
  f.typed = "top_set || {KK}";
  t = plo_filter_text(f, "plo4");
  CHECK(t.error.empty() && !t.whole_pl2 && t.reads == 1);
  CHECK_STR(t.text, std::string("made:top_set || {KK**}"));
  // hand_expr ANDed as one braced term.
  f.hand_expr = "AA";
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.text, std::string("(made:top_set || {KK**}) && {AA**}"));
  f.typed = "QQ**";
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.text, std::string("{QQ**} && {AA**}"));
  f.typed.clear();
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.text, std::string("{AA**}"));
  // Errors: the part, its offset; the other part still applies.
  f.typed = "AKs";
  f.hand_expr = "AA";
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.error_part, std::string("typed"));
  CHECK(t.error_pos == 0 && t.error_len == 3);
  CHECK_STR(t.text, std::string("{AA**}"));
  f.typed = "set";
  f.hand_expr = "AA,AKs";
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.error_part, std::string("hand_expr"));
  CHECK(t.error_pos == 3 && t.error_len == 3);
  CHECK_STR(t.text, std::string("made:set"));
  f.hand_expr = "AA} || {KK";
  t = plo_filter_text(f, "plo4");
  CHECK(t.error_part == "hand_expr" && t.error_pos == 2);
  // hand_expr is always PL2, even when it looks like a category key.
  f.typed.clear();
  f.hand_expr = "top_set";
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.error_part, std::string("hand_expr"));
  // PL2 warnings come with offsets into their part.
  f.hand_expr = "AA@0.5";
  t = plo_filter_text(f, "plo4");
  CHECK(t.error.empty() && !t.warnings.empty() && t.warnings[0].offset == 2);
  // PLO5.
  f.hand_expr.clear();
  f.typed = "AAA**";
  t = plo_filter_text(f, "plo5");
  CHECK(t.error.empty() && t.text == "AAA**");
  // Suit rows are hold'em's: ignored for PLO, and said so.
  f.suits = {1};
  CHECK(plo_filter_text(f, "plo4").suits_ignored);
}

TEST(app_pl6_filter_plo_picks) {
  FilterSet f;
  f = toggled_pick(f, "made:top_set", false);
  f = toggled_pick(f, "made:set", false);
  f = toggled_pick(f, "draw:wrap", true);
  f = toggled_pick(f, "flag:nuts", false);
  f = toggled_pick(f, "eq:50-75", false);
  CHECK_STR(plo_picks_expression(f.picks),
            std::string("(made:top_set || made:set) && (!draw:wrap) && (flag:nuts) && "
                        "(eq >= 50 && eq < 75)"));
  PloFilterText t = plo_filter_text(f, "plo4");
  CHECK(t.error.empty());
  CHECK_STR(t.text,
            std::string("(made:top_set || made:set) && !draw:wrap && flag:nuts && eq >= 50 && eq < 75"));
  CHECK(t.reads == 3);
  // A PLO key unknown to the engine is an error at the picks.
  f = toggled_pick(FilterSet{}, "made:nope", false);
  t = plo_filter_text(f, "plo4");
  CHECK_STR(t.error_part, std::string("picks"));
  // Custom groups wait for PL6x.
  f = toggled_pick(FilterSet{}, "custom:TRASH", false);
  t = plo_filter_text(f, "plo4");
  CHECK(t.error_part == "picks" && t.error.find("custom") != std::string::npos);
  // Every text the filter field produces is accepted by the engine's parser.
  for (const char* typed : {"AA**:$ds", "{AA**} && !wrap", "eq > 40 || nuts"}) {
    FilterSet g;
    g.typed = typed;
    g.hand_expr = "$ds";
    const PloFilterText x = plo_filter_text(g, "plo4");
    CHECK(x.error.empty());
    CHECK(api::check_hand_filter("plo4", x.text).status.ok());
  }
}

TEST(app_pl6_filter_deep_link_hand_expr) {
  // Deep links carry hand_expr in the `f=` JSON ("hand"), only when set: other links are unchanged.
  ViewState v;
  v.filter.typed = "top_pair";
  const std::string plain = encode_link_view(v);
  const auto f = plain.find(";f=");
  CHECK(f != std::string::npos);
  if (f != std::string::npos)
    CHECK_STR(base64url_decode(plain.substr(f + 3)).value_or(""), "{\"expr\":\"top_pair\"}");
  CHECK(decode_link_view(plain).filter == v.filter);
  v.filter.hand_expr = "AA**:$ds";
  CHECK(encode_link_view(v) != plain);
  CHECK(decode_link_view(encode_link_view(v)).filter == v.filter);
  // hand_expr as the only clause survives (it used to leave an empty `f=` object).
  ViewState h;
  h.filter.hand_expr = "(AA**,KK**):$ds";
  const ViewState back = decode_link_view(encode_link_view(h));
  CHECK(back.filter == h.filter && !back.filter.empty());
  CHECK_STR(back.filter.hand_expr, h.filter.hand_expr);
}
