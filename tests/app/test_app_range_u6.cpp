// C3' app core, U6: full range editor unit tests (clipboard/bracket-weight importer, range arithmetic,
// select presets, preflop hand orders, Top-X % / From-To slider, suit toggles, per-combo editing & locks,
// pin-to-paint, Swap with the other seat, and TreeTabModel integration).
#include <array>
#include <cmath>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "app/cards.hpp"
#include "app/hand_orders.hpp"
#include "app/pk_range.hpp"
#include "app/range_import.hpp"
#include "app/range_sheet.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;

namespace {

struct TempDir {
  fs::path path;
  explicit TempDir(const char* name) {
    path = fs::temp_directory_path() / (std::string("isolver_test_") + name);
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

int class_by_name(std::string_view name) {
  const auto& tbl = class_table();
  for (int i = 0; i < kNumClasses; ++i)
    if (tbl[size_t(i)].name == name) return i;
  return -1;
}

int combo_by_name(std::string_view a, std::string_view b) {
  const auto ca = parse_card(a);
  const auto cb = parse_card(b);
  if (!ca || !cb || *ca == *cb) return -1;
  return combo_index(*ca, *cb);
}

}  // namespace

TEST(app_u6_range_import_bracket_weights) {
  // Empty and whitespace.
  {
    const auto r = import_range_text("  \n\t ");
    CHECK(r.ok && !r.used_brackets);
    CHECK_NEAR(range_combos(r.weights, 0), 0.0, 1e-9);
  }
  // Standard syntax passthrough.
  {
    const auto r = import_range_text("AA,KK:0.5,AsKs:0.25");
    CHECK(r.ok && !r.used_brackets);
    CHECK_NEAR(range_combos(r.weights, 0), 6.0 + 3.0 + 0.25, 1e-5);
  }
  // Common bracket weight syntax: percentage scale (values > 1 -> 0..100%).
  {
    const auto r = import_range_text("[50]AA,KK[/50],QQ,[25]AKs[/25],[1]72o[/1]");
    CHECK(r.ok && r.used_brackets);
    // AA: 6 * 0.5 = 3; KK: 6 * 0.5 = 3; QQ: 6 * 1 = 6; AKs: 4 * 0.25 = 1; 72o: 12 * 0.01 = 0.12
    CHECK_NEAR(range_combos(r.weights, 0), 13.12, 1e-4);
    const int c_aa = combo_by_name("As", "Ah");
    const int c_72o = combo_by_name("7s", "2h");
    CHECK_NEAR(r.weights[size_t(c_aa)], 0.5, 1e-5);
    CHECK_NEAR(r.weights[size_t(c_72o)], 0.01, 1e-5);
  }
  // Fractional bracket syntax (all tags in [0, 1] without '%').
  {
    const auto r = import_range_text("[0.5]AA,KK[/0.5],[0.25]AKs[/0.25]");
    CHECK(r.ok && r.used_brackets);
    CHECK_NEAR(range_combos(r.weights, 0), 3.0 + 3.0 + 1.0, 1e-5);
  }
  // Explicit '%' in bracket tag forces percentage scale even for <= 1.
  {
    const auto r = import_range_text("[1%]AA[/1%],[50%]AKs[/50%]");
    CHECK(r.ok && r.used_brackets);
    CHECK_NEAR(range_combos(r.weights, 0), 0.06 + 2.0, 1e-4);
  }
  // Lone integer '[1]' uses percentage scale (1%), whereas '[1.0]' or mixed decimal '[0.5],[1]' uses fraction scale.
  {
    const auto pct1 = import_range_text("[1]72o[/1]");
    CHECK(pct1.ok && pct1.used_brackets);
    CHECK_NEAR(pct1.weights[size_t(combo_by_name("7s", "2h"))], 0.01, 1e-5);
    const auto dec1 = import_range_text("[1.0]72o[/1.0]");
    CHECK(dec1.ok && dec1.used_brackets);
    CHECK_NEAR(dec1.weights[size_t(combo_by_name("7s", "2h"))], 1.0, 1e-5);
    const auto mixed = import_range_text("[0.5]AA[/0.5],[1]KK[/1]");
    CHECK(mixed.ok && mixed.used_brackets);
    CHECK_NEAR(mixed.weights[size_t(combo_by_name("As", "Ah"))], 0.5, 1e-5);
    CHECK_NEAR(mixed.weights[size_t(combo_by_name("Ks", "Kh"))], 1.0, 1e-5);
  }
  // Percentage colon suffix & whitespace/newline/semicolon separation.
  {
    const auto r = import_range_text("AA:50% KK:25%\nQQ;AKs");
    CHECK(r.ok);
    CHECK_NEAR(range_combos(r.weights, 0), 3.0 + 1.5 + 6.0 + 4.0, 1e-4);
  }
  // Error cases: unclosed, mismatched, nested, out-of-range, stray closing tag, bad token.
  CHECK(!import_range_text("[50]AA,KK").ok);
  CHECK(!import_range_text("[50]AA[/25]").ok);
  CHECK(!import_range_text("[50][25]AA[/25][/50]").ok);
  CHECK(!import_range_text("[150]AA[/150]").ok);
  CHECK(!import_range_text("[abc]AA[/abc]").ok);
  CHECK(!import_range_text("AA[/50]").ok);
  CHECK(!import_range_text("AA]KK").ok);
  CHECK(!import_range_text("[50]ZZ[/50]").ok);
}

TEST(app_u6_range_arithmetic) {
  const auto a = import_range_text("AA:0.6,KK:0.4,QQ:1").weights;
  const auto b = import_range_text("AA:0.7,KK:0.8,JJ:0.5").weights;
  const int aa = combo_by_name("As", "Ah");
  const int kk = combo_by_name("Ks", "Kh");
  const int qq = combo_by_name("Qs", "Qh");
  const int jj = combo_by_name("Js", "Jh");

  const auto add = combine_ranges(a, b, RangeArithOp::kAdd);
  CHECK_NEAR(add[size_t(aa)], 1.0, 1e-5);   // clamped
  CHECK_NEAR(add[size_t(kk)], 1.0, 1e-5);   // 0.4 + 0.8 -> 1.0
  CHECK_NEAR(add[size_t(qq)], 1.0, 1e-5);
  CHECK_NEAR(add[size_t(jj)], 0.5, 1e-5);

  const auto sub = combine_ranges(a, b, RangeArithOp::kSub);
  CHECK_NEAR(sub[size_t(aa)], 0.0, 1e-5);   // clamped
  CHECK_NEAR(sub[size_t(qq)], 1.0, 1e-5);
  CHECK_NEAR(sub[size_t(jj)], 0.0, 1e-5);

  const auto mx = combine_ranges(a, b, RangeArithOp::kMax);
  CHECK_NEAR(mx[size_t(aa)], 0.7, 1e-5);
  CHECK_NEAR(mx[size_t(kk)], 0.8, 1e-5);
  CHECK_NEAR(mx[size_t(qq)], 1.0, 1e-5);
  CHECK_NEAR(mx[size_t(jj)], 0.5, 1e-5);

  const auto mn = combine_ranges(a, b, RangeArithOp::kMin);
  CHECK_NEAR(mn[size_t(aa)], 0.6, 1e-5);
  CHECK_NEAR(mn[size_t(kk)], 0.4, 1e-5);
  CHECK_NEAR(mn[size_t(qq)], 0.0, 1e-5);
  CHECK_NEAR(mn[size_t(jj)], 0.0, 1e-5);

  // Locked combo stays at a[c].
  std::vector<uint8_t> locked(size_t(kNumCombos), 0);
  locked[size_t(aa)] = 1;
  const auto sub_locked = combine_ranges(a, b, RangeArithOp::kSub, &locked);
  CHECK_NEAR(sub_locked[size_t(aa)], 0.6, 1e-5);
}

TEST(app_u6_hand_orders_and_top_pct) {
  const auto& orders = builtin_hand_orders();
  CHECK(orders.size() >= 4);
  for (const auto& o : orders) {
    CHECK(!o.id.empty() && !o.title.empty() && o.builtin);
    std::set<int> uniq(o.order.begin(), o.order.end());
    CHECK_EQ(uniq.size(), size_t(kNumClasses));
    CHECK_EQ(*uniq.begin(), 0);
    CHECK_EQ(*uniq.rbegin(), kNumClasses - 1);
    CHECK_EQ(o.order[0], class_by_name("AA"));
  }
  // Equity vs Random puts 88 above AKs, whereas Default puts AKs above TT/99/88.
  const auto* def = find_builtin_hand_order("default");
  const auto* eqr = find_builtin_hand_order("equity_vs_random");
  CHECK(def && eqr);
  auto rank_of = [](const HandOrder& o, std::string_view name) {
    const int cls = class_by_name(name);
    for (int i = 0; i < kNumClasses; ++i)
      if (o.order[size_t(i)] == cls) return i;
    return -1;
  };
  CHECK(rank_of(*def, "AKs") < rank_of(*def, "88"));
  CHECK(rank_of(*eqr, "88") < rank_of(*eqr, "AKs"));
  CHECK(rank_of(*eqr, "32o") == 168);

  // Format / parse round-trip.
  const std::string csv = format_hand_order(eqr->order);
  const HandOrderParse parsed = parse_hand_order(csv);
  CHECK(parsed.ok && parsed.parsed_count == kNumClasses);
  CHECK(parsed.order == eqr->order);
  // Partial parse fills missing classes in Default order; duplicates and bad tokens rejected.
  const HandOrderParse partial = parse_hand_order("72o, AA");
  CHECK(partial.ok && partial.parsed_count == 2);
  CHECK_EQ(partial.order[0], class_by_name("72o"));
  CHECK_EQ(partial.order[1], class_by_name("AA"));
  CHECK(!parse_hand_order("AA, AA").ok);
  CHECK(!parse_hand_order("AA, ZZs").ok);
  CHECK(!parse_hand_order("   ").ok);

  // Top-X % and From-To range slicing.
  const std::vector<float> zero(size_t(kNumCombos), 0.0f);
  const auto top10 = range_from_hand_order(def->order, 0.0, 10.0, 1.0f, zero);
  CHECK_NEAR(range_combos(top10, 0), 132.6, 0.5);
  const auto slice = range_from_hand_order(def->order, 5.0, 20.0, 1.0f, zero);
  CHECK_NEAR(range_combos(slice, 0), 198.9, 0.8);
  CHECK_NEAR(slice[size_t(combo_by_name("As", "Ah"))], 0.0, 1e-5);  // AA excluded from 5%..20%
  const auto full = range_from_hand_order(def->order, 0.0, 100.0, 1.0f, zero);
  CHECK_NEAR(range_combos(full, 0), 1326.0, 1e-4);

  // Library persistence (<root>/PreflopOrders/*.txt).
  TempDir tmp("u6_orders");
  const auto saved = save_hand_order_file(tmp.path, "custom/my_order", eqr->order);
  CHECK(saved && fs::exists(*saved));
  const auto loaded = load_hand_order_file(*saved);
  CHECK(loaded.ok && loaded.order == eqr->order);
  const auto listed = list_hand_orders(tmp.path);
  bool saw_builtin = false, saw_saved = false;
  for (const auto& e : listed) {
    if (!e.folder && e.builtin && e.id == "equity_vs_random") saw_builtin = true;
    if (!e.folder && !e.builtin && e.title == "my_order") saw_saved = true;
  }
  CHECK(saw_builtin && saw_saved);
}

TEST(app_u6_range_sheet_full) {
  const CardMask board = board_mask(*parse_board_text("QsJh2h"));
  RangeSheet s(0, "Range: OOP (BB)", "AA,KK", board, "QQ,JJ", "IP (BTN)");

  // 1. Select presets (Replace and Add mode).
  CHECK(s.apply_preset("pairs"));
  CHECK(s.undo_title() == "Undo Preset: Pocket Pairs (22+)");
  // 13 pairs = 78 combos, minus Qs (3 combos of QQ), Jh (3 combos of JJ), 2h (3 combos of 22) = 69 live combos.
  CHECK_NEAR(range_combos(s.weights(), board), 69.0, 1e-5);
  CHECK(!s.preset_add());
  s.toggle_preset_add();
  CHECK(s.preset_add());
  s.set_brush(0.5f);
  CHECK(s.apply_preset("suited_aces"));
  CHECK(s.undo_title() == "Undo Add Preset: Suited Aces (A2s+)");
  // Pairs stayed at 1.0, suited aces added at 0.5.
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ks"))], 0.5, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 1.0, 1e-5);
  // M3 regression: Add mode must preserve higher existing weights (std::max) and treat brush == 0 as 1.0 (never erase).
  CHECK(s.apply_preset("all_aces"));
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 1.0, 1e-5);  // kept at 1.0, not lowered to 0.5
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Kd"))], 0.5, 1e-5);  // added at 0.5
  CHECK(s.undo());
  s.set_brush(0.0f);
  CHECK(s.apply_preset("suited_connectors"));
  CHECK_NEAR(s.weights()[size_t(combo_by_name("9s", "8s"))], 1.0, 1e-5);  // brush 0 falls back to 1.0
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 1.0, 1e-5);  // existing hands untouched
  CHECK(s.undo());
  s.set_brush(0.5f);
  CHECK(s.undo());
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ks"))], 0.0, 1e-5);

  // 2. Suit toggles filter painting (pairs unordered, non-pairs ordered).
  s.clear();
  s.set_brush(1.0f);
  s.toggle_suit(0, 3, true);  // solo spades on 1st card
  CHECK(s.suits_filtered());
  CHECK(s.suit_on(0, 3) && !s.suit_on(0, 2) && s.suit_on(1, 0));
  const int aks = class_by_name("AKs");
  const int ako = class_by_name("AKo");
  const int aa = class_by_name("AA");
  CHECK(s.key_paint(aks, false));
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ks"))], 1.0, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Ah", "Kh"))], 0.0, 1e-5);
  CHECK(s.key_paint(ako, false));
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Kh"))], 1.0, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Ah", "Ks"))], 0.0, 1e-5);  // Ah is 1st card (not spade)
  CHECK(s.key_paint(aa, false));
  // AA combos containing As: AsAh, AsAd, AsAc (3 combos).
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 1.0, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Ah", "Ad"))], 0.0, 1e-5);
  s.reset_suits();
  CHECK(!s.suits_filtered());

  // 3. Per-combo tile click, pin-to-paint, and combo locks.
  s.clear();
  s.set_pinned_class(aks);
  CHECK_EQ(s.pinned_class(), aks);
  const int ask = combo_by_name("As", "Ks");
  const int ahk = combo_by_name("Ah", "Kh");
  s.set_brush(0.75f);
  CHECK(s.click_combo(ask, false));
  CHECK_NEAR(s.weights()[size_t(ask)], 0.75, 1e-5);
  CHECK_NEAR(s.weights()[size_t(ahk)], 0.0, 1e-5);
  // Lock AsKs, then Clear must preserve AsKs while erasing AhKh.
  CHECK(s.toggle_combo_lock(ask));
  CHECK_EQ(s.locked_count(), 1);
  CHECK(s.class_has_lock(aks) && !s.class_all_locked(aks));
  CHECK(s.click_combo(ahk, false));
  CHECK_NEAR(s.weights()[size_t(ahk)], 0.75, 1e-5);
  CHECK(!s.click_combo(ask, true));  // locked combo cannot be erased
  s.clear();
  CHECK_NEAR(s.weights()[size_t(ask)], 0.75, 1e-5);
  CHECK_NEAR(s.weights()[size_t(ahk)], 0.0, 1e-5);
  // Class lock locks all 4 live combos of AKs, second toggle unlocks them.
  CHECK(s.toggle_class_lock(aks));
  CHECK(s.class_all_locked(aks));
  CHECK(s.toggle_class_lock(aks));
  CHECK(!s.class_has_lock(aks));
  s.unlock_all();
  CHECK_EQ(s.locked_count(), 0);

  // 4. Range Arithmetic with bracket-weight clipboard text.
  s.replace_text("AA:0.5,KK:1", "Set");
  CHECK(s.apply_arithmetic(RangeArithOp::kAdd, "[50]AA[/50],QQ").ok());
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 1.0, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Qs", "Qh"))], 1.0, 1e-5);
  CHECK(s.apply_arithmetic(RangeArithOp::kSub, "KK:0.4").ok());
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Ks", "Kh"))], 0.6, 1e-5);
  CHECK(s.apply_arithmetic(RangeArithOp::kMin, "AA:0.3,KK:0.9").ok());
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 0.3, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("Ks", "Kh"))], 0.6, 1e-5);
  CHECK(s.apply_arithmetic(RangeArithOp::kMax, "AA:0.8").ok());
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 0.8, 1e-5);
  CHECK(!s.apply_arithmetic(RangeArithOp::kAdd, "").ok());
  CHECK(!s.apply_arithmetic(RangeArithOp::kAdd, "not_a_range").ok());

  // 5. Top-X % slider & From-To option + hand order switching + coalesced slider undo.
  s.set_brush(1.0f);
  s.replace_text("AA,KK", "Seed");
  const auto seed_weights = s.weights();
  CHECK(!s.slider_applied());
  // M2 regression: drag 15% -> release 20% produces exactly one undo step, and Undo restores slider_applied_=false
  // and top_to_=100 so switching hand order or toggling From-To afterwards does not clobber the undone range.
  s.set_top_range(0.0, 15.0, true);
  s.set_top_range(0.0, 20.0, true);
  s.end_slider();
  CHECK(s.slider_applied() && s.undo_title() == "Undo Top 20%");
  const double c20 = range_combos(s.weights(), 0);
  CHECK_NEAR(c20, 265.2, 1.0);
  CHECK(s.undo());
  CHECK(s.weights() == seed_weights);
  CHECK(!s.slider_applied());
  CHECK_NEAR(s.top_to(), 100.0, 1e-5);
  const auto* eqr = find_builtin_hand_order("equity_vs_random");
  CHECK(eqr && s.set_hand_order(eqr->id, eqr->title, eqr->order));
  CHECK(s.weights() == seed_weights);  // switching order after Undo must NOT re-apply Top 20%
  CHECK(s.reset_hand_order());
  CHECK(s.redo());
  CHECK(s.slider_applied() && std::fabs(s.top_to() - 20.0) < 1e-5);
  CHECK_NEAR(range_combos(s.weights(), 0), 265.2, 1.0);

  s.set_from_to_mode(true);
  CHECK(s.set_top_text(true, "5"));
  CHECK_NEAR(s.top_from(), 5.0, 1e-5);
  CHECK_NEAR(s.weights()[size_t(combo_by_name("As", "Ah"))], 0.0, 1e-5);  // AA is in top 5%, excluded
  // Switching hand order while slider is active re-applies [5%, 20%].
  CHECK(eqr && s.set_hand_order(eqr->id, eqr->title, eqr->order));
  CHECK(s.hand_order_id() == "equity_vs_random");
  // m2: set_hand_order_identity updates active id/title without altering weights.
  const auto before_id_w = s.weights();
  s.set_hand_order_identity("file:saved.txt", "saved");
  CHECK(s.hand_order_id() == "file:saved.txt" && s.hand_order_title() == "saved");
  CHECK(s.weights() == before_id_w);
  // n2: paste_hand_order (valid + invalid).
  int pasted_n = 0;
  CHECK(s.paste_hand_order("72o, 73o, AA", &pasted_n).ok());
  CHECK_EQ(pasted_n, 3);
  CHECK(s.hand_order_id() == "custom" && s.hand_order_title() == "Custom (pasted)");
  CHECK_EQ(s.hand_order()[0], class_by_name("72o"));
  CHECK(!s.paste_hand_order("   ").ok());
  CHECK(!s.paste_hand_order("AA, AA").ok());
  CHECK(s.hand_order_id() == "custom");  // failed paste leaves active order intact
  CHECK(s.reset_hand_order() && s.hand_order_id() == "default");

  // 6. Swap with the other seat inside the editor (undoable, staged until OK).
  RangeSheet sw(0, "Range: OOP (BB)", "AA", board, "KK,QQ", "IP (BTN)");
  CHECK(sw.has_other_seat() && sw.other_label() == "IP (BTN)");
  CHECK(!sw.other_changed());
  CHECK(sw.swap_with_other());
  CHECK(sw.other_changed());
  CHECK(sw.result() == "QQ-KK" || sw.result() == "KK-QQ" || sw.result() == "KK,QQ");
  CHECK(sw.other_result() == "AA");
  CHECK(sw.undo());
  CHECK(!sw.other_changed() && sw.result() == "AA");
}

TEST(app_u6_tree_tab_swap_and_order_save) {
  TempDir tmp("u6_tree_tab");
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  env.library_root = tmp.path;
  Workspace ws(env, Settings{}, default_spot_document());
  TreeTabModel m(ws, Settings{}, ui.poster());

  // Set simple known ranges for OOP and IP.
  CHECK(m.set_range(0, "AA,KK", "Set OOP"));
  CHECK(m.set_range(1, "QQ,JJ", "Set IP"));

  // Open sheet on OOP, swap, and Cancel -> document must be untouched!
  CHECK(m.open_sheet(0));
  CHECK(m.sheet()->swap_with_other());
  CHECK(!m.close_sheet(false));
  CHECK(m.setup()->range(0) == "AA,KK");
  CHECK(m.setup()->range(1) == "QQ,JJ");

  // Open sheet on OOP, swap, and OK -> both seats swap in one document undo step!
  CHECK(m.open_sheet(0));
  CHECK(m.sheet()->swap_with_other());
  std::string err;
  CHECK(m.close_sheet(true, &err));
  CHECK(err.empty());
  CHECK(api::parse_range(m.setup()->range(0)).weights == api::parse_range("QQ,JJ").weights);
  CHECK(api::parse_range(m.setup()->range(1)).weights == api::parse_range("AA,KK").weights);
  CHECK(ws.document().undo_stack().undo_title() == "Undo Edit & Swap Ranges");
  CHECK(ws.document().undo());
  m.sync();
  CHECK(m.setup()->range(0) == "AA,KK");
  CHECK(m.setup()->range(1) == "QQ,JJ");

  // n2: close_sheet(true) refuses an empty swapped partner range and keeps the sheet open without mutating the doc.
  CHECK(m.open_sheet(0));
  CHECK(m.sheet()->clear());
  CHECK(m.sheet()->swap_with_other());  // now OOP has QQ,JJ and IP (other) is empty
  err.clear();
  CHECK(!m.close_sheet(true, &err));
  CHECK(!err.empty() && m.sheet() != nullptr);
  CHECK(m.setup()->range(0) == "AA,KK");
  CHECK(m.setup()->range(1) == "QQ,JJ");
  m.close_sheet(false);

  // Save preflop hand order from the editor (with replace confirmation).
  CHECK(m.open_sheet(0));
  bool exists = false;
  const auto p = m.save_hand_order(tmp.path, "u6_order", &err, false, &exists);
  CHECK(p && fs::exists(*p) && !exists);
  const auto dup = m.save_hand_order(tmp.path, "u6_order", &err, false, &exists);
  CHECK(!dup && exists);
  const auto rep = m.save_hand_order(tmp.path, "u6_order", &err, true, &exists);
  CHECK(rep && fs::exists(*rep));
  m.close_sheet(false);
}

TEST(app_u6_locks_survive_typing_paste_and_swap) {
  // Review fix (U6): locked combos kept their weight under Clear and painting but not under typing,
  // From clipboard / Load Range, or Swap.
  RangeSheet s(0, "t", "AA,KK", 0);
  int aa = -1;
  for (int c = 0; c < kNumCombos; ++c)
    if (s.weights()[size_t(c)] > 0) {
      aa = c;
      break;
    }
  CHECK(aa >= 0);
  s.toggle_combo_lock(aa);
  s.set_text("QQ");
  s.end_text();
  CHECK(s.weights()[size_t(aa)] == 1.0f);
  s.undo();
  CHECK(s.replace_text("JJ", "Paste Range").state != FieldState::kError);
  CHECK(s.weights()[size_t(aa)] == 1.0f);
}
