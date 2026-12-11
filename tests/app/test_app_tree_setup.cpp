// C3' S2 U3: the Tab 1 setup model without a window: field <-> gs.spot/2 mapping and validation (SpotSetup),
// board text, check_spot pointers to fields, the estimate presentation, built-in templates and the range
// editor sheet (painting, text sync, invert, its own undo).
#include <cmath>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app/pk_combo.hpp"
#include "app/range_sheet.hpp"
#include "app/spot_document.hpp"
#include "app/spot_estimate.hpp"
#include "app/features.hpp"
#include "app/spot_setup.hpp"
#include "app/spot_templates.hpp"
#include "gpusolver/api/poker.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
using nlohmann::json;

namespace {

SpotSetup default_setup() {
  const auto s = SpotSetup::parse(default_spot_document().spot_json);
  return *s;
}

json j_of(const std::string& s) { return json::parse(s); }

}  // namespace

TEST(app_tree_field_table) {
  // The Slint fields[] index is the table's order: a change here must change ui/tree/*.slint too.
  CHECK_EQ(int(setup_fields().size()), kNumSetupFields);
  CHECK_EQ(field_index("range.oop"), 0);
  CHECK_EQ(field_index("range.ip"), 1);
  CHECK_EQ(field_index("board"), 2);
  CHECK_EQ(field_index("pot"), 3);
  CHECK_EQ(field_index("size.flop.oop.bet"), 9);
  CHECK_EQ(field_index("size.turn.donk"), 17);
  CHECK_EQ(field_index("size.river.donk"), 22);
  CHECK_EQ(field_index("opt.allin_threshold"), 23);
  CHECK_EQ(field_index("opt.one_size.raise"), 33);
  CHECK_EQ(field_index("calc.threads"), 34);
  CHECK_EQ(field_index("calc.max_iter"), 36);
  CHECK_EQ(field_index("stack.eff"), 37);
  CHECK_EQ(field_index("opt.bets.flop"), 38);
  CHECK_EQ(field_index("opt.bets.river"), 40);
  CHECK_EQ(field_index("opt.merging_pct"), 41);
  CHECK_EQ(field_index("calc.max_seconds"), 42);
  CHECK_EQ(field_index("nope"), -1);
  for (int i = 0; i < kNumSetupFields; ++i) CHECK_EQ(field_index(setup_fields()[size_t(i)].id), i);
  CHECK(is_calc_field("calc.accuracy") && !is_calc_field("pot"));
  CHECK(edit_label("range.oop") == "Edit OOP Range");
}

TEST(app_tree_numbers_and_board_text) {
  CHECK(format_number(55) == "55");
  CHECK(format_number(27.5) == "27.5");
  CHECK(format_number(0.1) == "0.1");
  bool empty = false;
  CHECK(parse_number(" 12.5 ", &empty).value_or(0) == 12.5 && !empty);
  CHECK(!parse_number("", &empty) && empty);
  CHECK(!parse_number("12x", &empty) && !empty);
  std::string err;
  const auto b = parse_board_text("qs Jh 2h", &err);
  CHECK(b && b->size() == 3);
  CHECK(format_board(*b) == "QsJh2h");
  CHECK(parse_board_text("QsJh2h7c")->size() == 4);
  CHECK(!parse_board_text("QsQs2h", &err) && err.find("duplicate") != std::string::npos);
  CHECK(!parse_board_text("QsJh", &err) && err.find("3") != std::string::npos);
  CHECK(!parse_board_text("QsJx2h", &err) && err.find("Jx") != std::string::npos);
  CHECK(parse_board_text("")->empty());
  const auto span = range_error_span("AA,KQx,QQ", "invalid range token 'KQx': bad suit");
  CHECK_EQ(span.first, 3);
  CHECK_EQ(span.second, 3);
  CHECK_EQ(range_error_span("AA", "no quote").first, -1);
}

TEST(app_tree_setup_reads_the_spot) {
  const SpotSetup s = default_setup();
  CHECK(s.seat_id(0) == "BB" && s.seat_id(1) == "BTN");
  CHECK(s.seat_label(0) == "OOP (BB)");
  CHECK(s.value("board") == "QsJh2h");
  CHECK(s.value("pot") == "55");
  CHECK(s.value("stack.ip") == "975");
  CHECK(s.value("size.flop.oop.bet") == "33");
  CHECK(s.value("size.turn.ip.raise") == "3x");
  CHECK(s.value("size.turn.donk") == "");
  CHECK(s.value("opt.merging") == "0.1");
  CHECK(s.value("opt.add_allin_spr") == "1.5");
  CHECK(s.value("opt.raise_cap.flop") == "");
  CHECK(s.value("rake.pct") == "0");
  CHECK(s.value("rake.cap") == "");
  CHECK_EQ(int(s.board().size()), 3);
  CHECK_NEAR(s.spr(), 975.0 / 55.0, 1e-9);
  CHECK(s.sizes_equal());
  CHECK(!s.engine_syntax());
  CHECK(!s.flag("opt.add_allin") && !s.flag("opt.dont_3bet") && !s.flag("opt.cap_limit"));
  CHECK(s.choice("opt.force_flop") == "none");
  // Every field of a valid spot checks OK (empty optional fields are kEmpty, never errors).
  for (const auto& f : setup_fields()) {
    if (is_calc_field(f.id)) continue;
    const FieldCheck c = s.check(f.id, s.value(f.id));
    CHECK(c.state != FieldState::kError);
  }
  CHECK(s.check("range.oop", s.value("range.oop")).summary.find("combos") != std::string::npos);
}

TEST(app_tree_setup_validates_and_applies) {
  const SpotSetup s = default_setup();
  // Range: the engine's message names the token; the document is not touched.
  FieldCheck c;
  CHECK(!s.apply("range.oop", "AA,KQx", false, &c));
  CHECK(c.state == FieldState::kError);
  CHECK(c.message.find("KQx") != std::string::npos);
  CHECK_EQ(c.error_pos, 3);
  const auto r = s.apply("range.oop", "AA,KK", false, &c);
  CHECK(r && c.ok());
  CHECK(j_of(*r)["seats"][0]["range"] == "AA,KK");
  // Board: normalized, and the street follows the card count.
  const auto b = s.apply("board", "qs jh 2h 7c");
  CHECK(b && j_of(*b)["start"]["board"] == "QsJh2h7c" && j_of(*b)["start"]["street"] == "turn");
  CHECK(!s.apply("board", "QsJh"));
  // Pot: equal halves of committed follow.
  const auto p = s.apply("pot", "60");
  CHECK(p && j_of(*p)["start"]["pot"] == 60 && j_of(*p)["seats"][0]["committed"] == 30 &&
        j_of(*p)["seats"][1]["committed"] == 30);
  CHECK(!s.apply("pot", "0"));
  CHECK(!s.apply("pot", "abc"));
  // Stacks by seat.
  const auto st = s.apply("stack.ip", "500");
  CHECK(st && j_of(*st)["seats"][1]["stack"] == 500 && j_of(*st)["seats"][0]["stack"] == 975);
  // Sizes: Pio syntax checked by the engine; Same sizes writes both seats.
  CHECK(!s.apply("size.flop.oop.bet", "33, zz", false, &c));
  CHECK(c.state == FieldState::kError && c.error_pos >= 0);
  const auto sz = s.apply("size.flop.oop.bet", "33, 75", true);
  CHECK(sz);
  const SpotSetup s2 = *SpotSetup::parse(*sz);
  CHECK(s2.value("size.flop.oop.bet") == "33, 75" && s2.value("size.flop.ip.bet") == "33, 75");
  const auto sz1 = s.apply("size.flop.oop.bet", "50", false);
  CHECK(SpotSetup::parse(*sz1)->value("size.flop.ip.bet") == "33");
  CHECK(!SpotSetup::parse(*sz1)->sizes_equal());
  // Donk: "none" and "" are both valid.
  CHECK(s.apply("size.turn.donk", "none"));
  CHECK(s.apply("size.turn.donk", ""));
  // A Pio `c` raise gets the note.
  CHECK(s.check("size.turn.oop.raise", "50c").tip.find("over the call") != std::string::npos);
  // Options.
  const auto cap = s.apply("opt.raise_cap.turn", "2");
  CHECK(cap && j_of(*cap)["tree"]["raise_cap"][1] == 2 && j_of(*cap)["tree"]["raise_cap"][0].is_null());
  const auto cap0 = SpotSetup::parse(*cap)->apply("opt.raise_cap.turn", "");
  CHECK(cap0 && j_of(*cap0)["tree"]["raise_cap"].is_null());
  CHECK(!s.apply("opt.raise_cap.turn", "1.5"));
  const auto aa = s.apply("opt.add_allin_max_pot", "150");
  CHECK(aa && SpotSetup::parse(*aa)->flag("opt.add_allin"));
  const auto rake = s.apply("rake.pct", "5");
  CHECK(rake && j_of(*rake)["game"]["rake"]["pct"] == 5);
  CHECK(!s.apply("rake.pct", "101"));
  const auto one = s.apply("opt.one_size.bet", "50");
  CHECK(one && j_of(*one)["tree"]["one_size_after_raise"]["bet"] == "50");
  // Calc fields are never written into the spot.
  CHECK(!s.apply("calc.threads", "4"));
  // Accuracy shows chips of the pot.
  CHECK(s.check("calc.accuracy", "1").summary == "= 0.55 chips");
  // Every applied spot is still a valid spot for the engine.
  for (const auto* t : {&r, &b, &p, &st, &sz, &cap, &aa, &rake, &one})
    CHECK(api::check_spot(**t).status.ok());
}

TEST(app_tree_setup_flags_choices_actions) {
  const SpotSetup s = default_setup();
  const auto f = s.set_flag("opt.dont_3bet", true);
  CHECK(f && SpotSetup::parse(*f)->flag("opt.dont_3bet"));
  const auto a = s.set_flag("opt.add_allin", true);
  CHECK(a && SpotSetup::parse(*a)->flag("opt.add_allin"));
  CHECK(api::check_spot(*a).status.ok());
  const auto l = s.set_flag("opt.cap_limit", true);
  CHECK(l && j_of(*l)["tree"]["cap_mode"] == "limit");
  // PL3: off on a pot-limit spot writes "max" ("nl" is refused under pot-limit).
  {
    auto pj = j_of(*l);
    pj["game"]["limit"] = "pl";
    const auto ps = SpotSetup::parse(pj.dump());
    CHECK(ps.has_value());
    const auto off = ps->set_flag("opt.cap_limit", false);
    CHECK(off && j_of(*off)["tree"]["cap_mode"] == "max");
    CHECK(api::check_spot(*off).status.ok());
    const auto off_nl = SpotSetup::parse(*l)->set_flag("opt.cap_limit", false);
    CHECK(off_nl && j_of(*off_nl)["tree"]["cap_mode"] == "nl");
  }
  const auto ff = s.set_choice("opt.force_flop", "oop_bet");
  CHECK(ff && SpotSetup::parse(*ff)->choice("opt.force_flop") == "oop_bet");
  CHECK(!s.set_choice("opt.force_flop", "bogus"));
  const auto sx = s.set_choice("tree.syntax", "engine");
  CHECK(sx && SpotSetup::parse(*sx)->engine_syntax());
  const auto sw = s.swap_ranges();
  CHECK(sw && SpotSetup::parse(*sw)->range(0) == s.range(1));
  const auto diff = *s.apply("size.river.ip.raise", "4x");
  const auto cp = SpotSetup::parse(diff)->copy_sizes(0);
  CHECK(cp && SpotSetup::parse(*cp)->sizes_equal() && SpotSetup::parse(*cp)->value("size.river.ip.raise") == "3x");
  const auto wr = s.with_range(1, " AA ");
  CHECK(wr && SpotSetup::parse(*wr)->range(1) == "AA");
}

TEST(app_tree_setup_pointers) {
  const SpotSetup s = default_setup();
  CHECK(s.field_for_pointer("/seats/0/range") == "range.oop");
  CHECK(s.field_for_pointer("/seats/1/range") == "range.ip");
  CHECK(s.field_for_pointer("/start/board") == "board");
  CHECK(s.field_for_pointer("/start/pot") == "pot");
  CHECK(s.field_for_pointer("/seats/1/stack") == "stack.ip");
  CHECK(s.field_for_pointer("/seats/0/committed") == "pot");
  CHECK(s.field_for_pointer("/tree/sizes/turn/1/raise") == "size.turn.ip.raise");
  CHECK(s.field_for_pointer("/tree/sizes/flop/0/bet") == "size.flop.oop.bet");
  CHECK(s.field_for_pointer("/tree/sizes/donk/river") == "size.river.donk");
  CHECK(s.field_for_pointer("/tree/raise_cap/2") == "opt.bets.river");  // L3: shown as bets per street
  CHECK(s.field_for_pointer("/tree/merging") == "opt.merging_pct");
  CHECK(s.field_for_pointer("/game/rake/pct") == "rake.pct");
  CHECK(s.field_for_pointer("/tree/kind") == "");
  // A spot whose board conflicts with nothing but whose range is empty: check_spot's pointer maps back.
  json j = j_of(default_spot_document().spot_json);
  j["tree"]["sizes"]["flop"][0]["bet"] = "zz";
  const api::SpotCheck chk = api::check_spot(j.dump());
  bool mapped = false;
  for (const auto& d : chk.diagnostics) mapped |= s.field_for_pointer(d.pointer) == "size.flop.oop.bet";
  CHECK(mapped);
}

TEST(app_tree_setup_rejects_bad_spots) {
  std::string err;
  CHECK(!SpotSetup::parse("[]", &err) && !err.empty());
  CHECK(!SpotSetup::parse(R"({"seats":[{"id":"A"}]})", &err));
  // gs.spot/1 members are not read.
  CHECK(!SpotSetup::parse(R"({"players":[{"id":"BB","role":"OOP","stack":90},{"id":"BTN","role":"IP","stack":100}]})"));
  // The first seat is OOP, whatever its id (spot_v2.md §3).
  const auto s = SpotSetup::parse(R"({"seats":[{"id":"BTN","stack":100,"range":"KK"},{"id":"BB","stack":90,"range":"AA"}]})");
  CHECK(s && s->seat_id(0) == "BTN" && s->range(0) == "KK" && s->value("stack.oop") == "100");
}

TEST(app_tree_estimate_view) {
  api::Estimate e;
  e.streets = {{api::Street::kFlop, 18, 1}, {api::Street::kTurn, 162, 49}, {api::Street::kRiver, 1412, 2352}};
  e.bytes = 1'720'000'000;
  e.bytes_available = 16'000'000'000;
  e.details_json = R"({"backend":"hybrid","fits_gpu":true,"gpu_max_buffer":4000000000,"gpu_used":true})";
  EstimateView v = present_estimate(e, 0.70);
  CHECK(v.state == EstimateView::State::kOk);
  CHECK(!v.red());
  CHECK(v.rows.size() >= 4);
  CHECK(v.rows[0].label == "decisions F/T/R" && v.rows[0].value == "18 / 162 / 1,412");
  CHECK(v.headline.find("fits") != std::string::npos);
  e.bytes = 12'000'000'000;  // 75% of the available RAM
  v = present_estimate(e, 0.70);
  CHECK(v.red());
  e.bytes = 1'000'000;
  e.details_json = R"({"backend":"hybrid","fits_gpu":false,"gpu_max_buffer":4000000000})";
  v = present_estimate(e, 0.70);
  CHECK(v.red());
  bool gpu_row = false;
  for (const auto& r : v.rows) gpu_row |= r.label == "GPU buffer" && r.warn;
  CHECK(gpu_row);
  // No time line while the engine reports no per-iteration cost.
  for (const auto& r : v.rows) CHECK(r.label != "est. time");
  e.est_ms_per_iteration = 20;
  api::Targets t;
  t.max_iterations = 100;
  v = present_estimate(e, 0.70, &t);
  CHECK(v.rows.back().label == "est. time");
  api::Estimate bad;
  bad.status.code = api::Code::kInvalidArgument;
  bad.status.message = "bad spot";
  v = present_estimate(bad, 0.7);
  CHECK(v.state == EstimateView::State::kError && v.headline == "bad spot");
  // The engine's device and backend details (eng_followups.md §1): Metal names its device; a resident device
  // (CUDA) shows the share of the river boards it holds; the automatic or fallback cpu choice shows as cpu.
  auto row = [](const EstimateView& ev, const std::string& label) -> const EstimateRow* {
    for (const auto& r : ev.rows)
      if (r.label == label) return &r;
    return nullptr;
  };
  api::Estimate g;
  g.bytes = 200'000'000;
  g.bytes_available = 16'000'000'000;
  g.details_json = R"({"backend":"hybrid","gpu_device":"Apple M4 Pro","gpu_resident":false,"gpu_max_buffer":4000000000,"fits_gpu":true,"gpu_used":true,"gpu":{"fraction":0.35}})";
  v = present_estimate(g, 0.70);
  CHECK(row(v, "GPU buffer") && row(v, "GPU buffer")->value == "OK");
  CHECK(row(v, "backend") && row(v, "backend")->value == "hybrid (CPU + Apple M4 Pro)");
  g.details_json = R"({"backend":"hybrid","gpu_device":"NVIDIA GeForce RTX 5070","gpu_resident":true,"gpu_max_buffer":0,"fits_gpu":true,"gpu_used":true,
    "gpu":{"fraction":0.9,"boards":43,"device_bytes":180000000,"host_pinned_bytes":1000,"memory_available":11000000000,"host_bytes":200001000}})";
  v = present_estimate(g, 0.70);
  CHECK(!v.red());
  CHECK(row(v, "GPU memory") && row(v, "GPU memory")->value == "90% of the river boards, 180.0 MB of 11.00 GB free");
  CHECK(row(v, "backend") && row(v, "backend")->value == "hybrid (CPU + NVIDIA GeForce RTX 5070)");
  g.details_json = R"({"backend":"hybrid","gpu_device":"NVIDIA GeForce RTX 5070","gpu_resident":true,"gpu_max_buffer":0,"fits_gpu":true,"gpu_used":false,"gpu":null})";
  g.warnings = {"automatic backend: cpu (the arena fits the CPU's cache)"};
  v = present_estimate(g, 0.70);
  CHECK(row(v, "backend") && row(v, "backend")->value == "cpu");
  CHECK(v.warnings == g.warnings);
  g.details_json = R"({"backend":"hybrid","gpu_device":"","gpu_resident":false,"gpu_max_buffer":0,"fits_gpu":false,"gpu_used":false,"gpu":null})";
  v = present_estimate(g, 0.70);
  CHECK(!v.red() && row(v, "GPU buffer")->value == "no GPU (runs on the CPU)" && row(v, "backend")->value == "cpu");
  g.details_json = R"({"backend":"cpu"})";
  v = present_estimate(g, 0.70);
  CHECK(row(v, "backend") && row(v, "backend")->value == "cpu" && !row(v, "GPU buffer"));
  CHECK(estimate_engine_id("hu_postflop_stub") == "hu_postflop");
  CHECK(estimate_engine_id("other") == "other");
  CHECK(estimate_engine_id("hu_postflop_stub_warmup") == "hu_postflop");
  CHECK(estimate_engine_id("hu_postflop_fixtures") == "hu_postflop");
  CHECK(estimate_engine_id("hu_postflop_omaha") == "hu_postflop_omaha");  // PL4b: a real engine of its own
}

TEST(app_tree_estimate_worker) {
  ManualPoster ui;
  EstimateWorker w(ui.poster());
  int got = 0;
  api::Estimate last;
  w.on_result = [&](const std::string&, const api::EngineOptions&, const api::Estimate& e) {
    ++got;
    last = e;
  };
  const auto t0 = EstimateWorker::Clock::now();
  api::EngineOptions o;
  o.engine_id = "hu_postflop_stub";
  w.request(default_spot_document().spot_json, o, t0);
  CHECK(!w.tick(t0 + std::chrono::milliseconds(10)));  // still within the debounce
  CHECK(w.waiting());
  CHECK(w.tick(t0 + EstimateWorker::kDebounce));
  CHECK(test::wait_until(10, [&] {
    ui.drain();
    return got == 1;
  }));
  CHECK(last.status.ok());
  CHECK(last.bytes > 0);
  CHECK(!last.streets.empty());
  // Two quick requests: only the newest answers.
  w.request("{}", o, t0);
  CHECK(w.tick(t0 + EstimateWorker::kDebounce));
  w.request(default_spot_document().spot_json, o, t0);
  CHECK(w.tick(t0 + EstimateWorker::kDebounce));
  CHECK(test::wait_until(10, [&] {
    ui.drain();
    return !w.running() && got >= 2;
  }));
  ui.drain();
  CHECK(last.status.ok());
}

TEST(app_tree_templates) {
  const auto list = setup_templates({});
  CHECK(list.size() == builtin_setups().size());
  CHECK(list[0].builtin && list[0].title == "SRP BB vs BTN 100bb");
  for (const auto& b : builtin_setups()) {
    const std::string s = builtin_spot_json(b, "Td9d4c");
    const api::SpotCheck c = api::check_spot(s);
    CHECK(c.status.ok());
    for (const auto& d : c.diagnostics) CHECK(d.severity < 2);
  }
  // A built-in setup keeps the board and the rake.
  json cur = j_of(default_spot_document().spot_json);
  cur["start"]["board"] = "Td9d4c7h";
  cur["game"]["rake"]["pct"] = 5;
  const auto r = apply_setup_template(cur.dump(), list[2]);
  CHECK(r);
  const json j = j_of(*r);
  CHECK(j["start"]["board"] == "Td9d4c7h" && j["start"]["street"] == "turn");
  CHECK(j["game"]["rake"]["pct"] == 5);
  CHECK(j["seats"][0]["id"] == "SB");
  std::string err;
  CHECK(!apply_setup_template(cur.dump(), SetupTemplate{"builtin:nope", "x", {}, true}, &err) && !err.empty());
  CHECK(!apply_setup_template(cur.dump(), SetupTemplate{"file:x", "x", "/nonexistent/x.ispot", false}, &err));
  // The bundled examples load as file templates.
  const auto files = list_templates(std::filesystem::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples", {});
  const auto all = setup_templates(files);
  CHECK(all.size() > list.size());
  CHECK(apply_setup_template(cur.dump(), all.back()));
}

TEST(app_tree_range_sheet) {
  const CardMask board = board_mask(*parse_board_text("QsJh2h"));
  RangeSheet s(0, "Range: OOP (BB)", "AA,KK", board);
  CHECK(s.text() == "AA,KK");
  CHECK(!s.changed());
  CHECK(!s.can_undo());
  const std::string cap0 = s.caption();
  CHECK(cap0.find("12.0 combos") != std::string::npos);
  // Paint QQ (class 14 = row 1 col 1? use the engine's names to find it).
  const auto names = api::class_names();
  int qq = -1, aks = -1;
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == "QQ") qq = int(i);
    if (names[i] == "AKs") aks = int(i);
  }
  CHECK(qq >= 0 && aks >= 0);
  CHECK(s.press(qq, false, false));
  s.drag(aks);
  CHECK(s.release());
  CHECK(s.changed());
  CHECK(s.can_undo());
  CHECK(s.text().find("QQ") != std::string::npos);
  CHECK(s.text().find("AKs") != std::string::npos);
  const uint32_t rev = s.text_revision();
  // Undo restores; redo replays.
  CHECK(s.undo());
  CHECK(s.result() == api::format_range(api::parse_range("AA,KK").weights));
  CHECK(s.text_revision() != rev);
  CHECK(s.redo());
  CHECK(s.result().find("QQ") != std::string::npos);
  // Text box: live parse; a burst is one step; an invalid text keeps the weights.
  CHECK(s.set_text("AA").ok());
  CHECK(s.set_text("AA,K").state == FieldState::kError);
  CHECK(s.set_text("AA,KK,QQ").ok());
  s.end_text();
  CHECK(s.result() == "QQ+");
  CHECK(s.undo_title() == "Undo Typing");
  CHECK(s.undo());
  CHECK(s.result().find("AKs") != std::string::npos);
  // Invert and Clear.
  CHECK(s.clear());
  CHECK(s.result().empty());
  CHECK(s.invert());
  CHECK(s.result() == "22+,A2s+,K2s+,Q2s+,J2s+,T2s+,92s+,82s+,72s+,62s+,52s+,42s+,32s,A2o+,K2o+,Q2o+,J2o+,T2o+,92o+,82o+,72o+,62o+,52o+,42o+,32o" ||
        api::parse_range(s.result()).combos > 1325.9);
  CHECK(s.undo() && s.result().empty());
  // Brush presets and a half-weight stroke.
  CHECK(s.brush_preset(2));
  CHECK_NEAR(s.brush(), 0.5, 1e-6);
  CHECK(s.key_paint(qq, false));
  CHECK_NEAR(range_combos(s.weights(), board), 1.5, 1e-6);  // QQ: 3 live combos (Qs on the board) at 0.5
  CHECK(s.result().find("0.5") != std::string::npos);
  // An invalid text opens as an empty range with the message.
  RangeSheet bad(1, "Range: IP", "AA,zz", board);
  CHECK(bad.text_check().state == FieldState::kError);
  CHECK(bad.result().empty());
}

// L4: Select All and the hovered class's combo tiles (ui_layout_plan.md §3.4).
TEST(app_tree_range_sheet_l4_select_all_and_tiles) {
  const CardMask board = board_mask(*parse_board_text("QsJh2h"));
  RangeSheet s(0, "Range: OOP (BB)", "AKs:0.5,QQ", board);
  CHECK(s.select_all());
  CHECK(s.undo_title() == "Undo Select All");
  CHECK(api::parse_range(s.result()).combos > 1325.9);
  CHECK(s.undo());
  const auto names = api::class_names();
  int aks = -1, qq = -1, ako = -1;
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == "AKs") aks = int(i);
    if (names[i] == "QQ") qq = int(i);
    if (names[i] == "AKo") ako = int(i);
  }
  CHECK(aks >= 0 && qq >= 0 && ako >= 0);
  const auto t = s.combo_tiles(aks);
  CHECK_EQ(t.size(), size_t(4));
  CHECK_EQ(s.hand_cards(), 2);
  for (const auto& x : t) {
    CHECK_EQ(x.cards.size(), size_t(s.hand_cards()));
    CHECK_NEAR(x.weight, 0.5, 1e-6);
    CHECK(card_rank(x.cards[0]) > card_rank(x.cards[1]));  // high card first
    CHECK(card_suit(x.cards[0]) == card_suit(x.cards[1]));
    CHECK(!x.blocked);
  }
  const auto p = s.combo_tiles(qq);
  CHECK_EQ(p.size(), size_t(6));
  int blocked = 0;
  for (const auto& x : p) blocked += x.blocked ? 1 : 0;
  CHECK_EQ(blocked, 3);  // Qs is on the board
  CHECK_EQ(s.combo_tiles(ako).size(), size_t(12));
  // The Browser's tile order (tile_slot): ♠♠ ♥♥ ♦♦ ♣♣; the offsuit tiles in rows of the ace's suit.
  for (size_t i = 0; i < t.size(); ++i) CHECK_EQ(card_suit(t[i].cards[0]), 3 - int(i));
  {
    const auto o = s.combo_tiles(ako);
    for (size_t i = 1; i < o.size(); ++i) CHECK(tile_slot(o[i - 1].combo) < tile_slot(o[i].combo));
    CHECK(card_suit(o[1].cards[0]) == 3 && card_suit(o[1].cards[1]) == 1);  // A♠K♦
    CHECK(card_suit(o[3].cards[0]) == 2 && card_suit(o[3].cards[1]) == 3);  // A♥K♠ opens the second row
  }
  CHECK(s.combo_tiles(-1).empty() && s.combo_tiles(kNumClasses).empty());
  // Every combo at once in the shared tile grid (the Browser's rule): suited 2 x 2, pair 3 x 2,
  // offsuit 3 x 4 (columns x rows).
  CHECK(tile_grid(int(t.size())) == (TileGrid{2, 2}));
  CHECK(tile_grid(int(p.size())) == (TileGrid{3, 2}));
  CHECK(tile_grid(int(s.combo_tiles(ako).size())) == (TileGrid{3, 4}));
  // A whole range from a file or the clipboard: one undo step, the box shows it formatted.
  const uint32_t rev = s.text_revision();
  CHECK(s.replace_text("QQ,KK,AA", "Load Range").ok());
  CHECK(s.text() == "QQ+" && s.text_revision() != rev);
  CHECK(s.undo_title() == "Undo Load Range");
  CHECK(!s.replace_text("AA,zz", "Paste Range").ok());
  CHECK(s.result() == "QQ+");
  CHECK(s.undo() && api::parse_range(s.result()).combos < 10);
}

// L4: the weight field's − / + and typed text, and the editor's menus (from the app core, not the view).
TEST(app_tree_range_sheet_l4_weight_field_and_menus) {
  RangeSheet s(0, "Range: OOP (BB)", "AA", board_mask(*parse_board_text("QsJh2h")));
  s.set_brush(0.5f);
  s.step_brush(1);
  CHECK_NEAR(s.brush(), 0.55, 1e-6);
  CHECK(s.brush_field_text() == "0.55");
  s.set_brush(0.98f);
  s.step_brush(1);
  CHECK_NEAR(s.brush(), 1.0, 1e-6);  // clamped
  CHECK(s.brush_field_text() == "1");
  s.set_brush(0.02f);
  s.step_brush(-1);
  CHECK_NEAR(s.brush(), 0.0, 1e-6);
  CHECK(s.brush_field_text() == "0");
  CHECK(s.set_brush_text("0.3") && std::abs(s.brush() - 0.3f) < 1e-6f);
  CHECK(s.set_brush_text(" 50 ") && std::abs(s.brush() - 0.5f) < 1e-6f);  // above 1: a percentage
  CHECK(s.set_brush_text("75%") && std::abs(s.brush() - 0.75f) < 1e-6f);
  CHECK(s.set_brush_text("1") && std::abs(s.brush() - 1.0f) < 1e-6f);
  CHECK(s.set_brush_text("250") && std::abs(s.brush() - 1.0f) < 1e-6f);  // clamped
  CHECK(!s.set_brush_text("abc") && !s.set_brush_text("") && !s.set_brush_text("0.5x"));
  CHECK(std::abs(s.brush() - 1.0f) < 1e-6f);  // unchanged by invalid text
  const auto menus = s.menus();
  // U6 shipped: all 6 range editor menus are visible.
  CHECK_EQ(menus.size(), size_t(6));
  CHECK(menus[0].title == "File" && menus[1].title == "Copy / Paste" && menus[2].title == "Preflop orders" &&
        menus[3].title == "Selection" && menus[4].title == "View" && menus[5].title == "Range Arithmetic");
  for (const auto& m : menus)
    for (const auto& it : m.items) {
      CHECK(it.title.find("(U") == std::string::npos);
      CHECK(it.title.find("v0.") == std::string::npos);
      CHECK(!it.id.empty());
    }
  CHECK(menus[3].items[3].id == "sheet.undo" && !menus[3].items[3].enabled);  // nothing to undo yet
  CHECK(menus[4].items[0].id == "sheet.weights" && menus[4].items[0].checked && s.show_weights());
  CHECK(s.select_all());
  s.toggle_show_weights();
  const auto after = s.menus();
  CHECK(after[3].items[3].enabled && !after[4].items[0].checked && !s.show_weights());
  {
    ScopedFeatureOverride ord(Feature::kRangeHandOrders, false);
    ScopedFeatureOverride ari(Feature::kRangeArithmetic, false);
    const auto hidden = s.menus();
    CHECK_EQ(hidden.size(), size_t(4));
    CHECK(hidden[0].title == "File" && hidden[1].title == "Copy / Paste" && hidden[2].title == "Selection" &&
          hidden[3].title == "View");
  }
}

// L3: the Pio-familiar tree tab's fields and flags over the same spot.
TEST(app_tree_setup_l3_fields) {
  const SpotSetup s = default_setup();
  CHECK(s.seat_count() == 2);
  CHECK(s.start_street() == 0);
  CHECK(!s.stacks_differ());
  CHECK(s.value("stack.eff") == "975");
  CHECK(s.value("opt.merging_pct") == "10");
  CHECK(s.value("opt.bets.flop") == "");
  CHECK(s.check("opt.bets.flop", "").summary == "no cap");
  // Effective stacks set every seat.
  const auto st = s.apply("stack.eff", "500");
  CHECK(st && SpotSetup::parse(*st)->value("stack.oop") == "500" && SpotSetup::parse(*st)->value("stack.ip") == "500");
  const auto diff = *s.apply("stack.ip", "900");
  CHECK(SpotSetup::parse(diff)->stacks_differ());
  CHECK(SpotSetup::parse(diff)->value("stack.eff") == "900");
  CHECK(SpotSetup::parse(diff)->check("stack.eff", "900").summary.find("differ") != std::string::npos);
  // The betting cap as bets: N bets = raise cap N - 1.
  const auto b = s.apply("opt.bets.turn", "3");
  CHECK(b && j_of(*b)["tree"]["raise_cap"][1] == 2 && j_of(*b)["tree"]["raise_cap"][0].is_null());
  CHECK(SpotSetup::parse(*b)->value("opt.bets.turn") == "3");
  CHECK(SpotSetup::parse(*b)->value("opt.raise_cap.turn") == "2");
  CHECK(!s.apply("opt.bets.turn", "0"));
  const auto b0 = SpotSetup::parse(*b)->apply("opt.bets.turn", "");
  CHECK(b0 && j_of(*b0)["tree"]["raise_cap"].is_null());
  // Merging in % of the pot <-> the stored fraction.
  const auto m = s.apply("opt.merging_pct", "12");
  CHECK(m && j_of(*m)["tree"]["merging"] == 0.12);
  CHECK(SpotSetup::parse(*m)->value("opt.merging_pct") == "12");
  for (const auto* t : {&*st, &diff, &*b, &*m}) CHECK(api::check_spot(*t).status.ok());
}

TEST(app_tree_setup_l3_box_flags) {
  const SpotSetup s = default_setup();
  CHECK(!s.flag("opt.add_allin.flop.oop") && !s.flag("opt.dont_3bet.turn"));
  // One box on: the global object appears, every other box says it is off.
  const auto a = s.set_flag("opt.add_allin.turn.ip", true);
  CHECK(a);
  const SpotSetup sa = *SpotSetup::parse(*a);
  CHECK(sa.flag("opt.add_allin.turn.ip"));
  CHECK(!sa.flag("opt.add_allin.turn.oop") && !sa.flag("opt.add_allin.flop.ip") && !sa.flag("opt.add_allin.river.ip"));
  CHECK(j_of(*a)["tree"]["add_allin"].is_object());
  CHECK(api::check_spot(*a).status.ok());
  // The limit field keeps every box as it was.
  const auto lim = sa.apply("opt.add_allin_max_pot", "500");
  CHECK(lim && SpotSetup::parse(*lim)->flag("opt.add_allin.turn.ip") && !SpotSetup::parse(*lim)->flag("opt.add_allin.flop.oop"));
  // Every box off and no global: a limit must not turn any box on, and clearing it drops the global again.
  CHECK(!j_of(s.json())["tree"].contains("add_allin") || j_of(s.json())["tree"]["add_allin"].is_null());
  const auto lim0 = s.apply("opt.add_allin_max_pot", "500");
  CHECK(lim0);
  const SpotSetup sl = *SpotSetup::parse(*lim0);
  for (const char* st : {"flop", "turn", "river"})
    for (const char* seat : {"oop", "ip"}) CHECK(!sl.flag(std::string("opt.add_allin.") + st + "." + seat));
  CHECK(j_of(*lim0)["tree"]["add_allin"]["max_pot_pct"] == 500);
  CHECK(sl.value("opt.add_allin_max_pot") == "500");
  CHECK(api::check_spot(*lim0).status.ok());
  const auto unlim = sl.apply("opt.add_allin_max_pot", "");
  CHECK(unlim);
  const SpotSetup su = *SpotSetup::parse(*unlim);
  CHECK(j_of(*unlim)["tree"]["add_allin"].is_null());
  CHECK(j_of(*unlim)["tree"]["sizes"]["flop"][0].count("add_allin") == 0);
  for (const char* st : {"flop", "turn", "river"})
    for (const char* seat : {"oop", "ip"}) CHECK(!su.flag(std::string("opt.add_allin.") + st + "." + seat));
  // All boxes on: no overrides left.
  std::string all = *a;
  for (const char* st : {"flop", "turn", "river"})
    for (const char* seat : {"oop", "ip"})
      all = *SpotSetup::parse(all)->set_flag(std::string("opt.add_allin.") + st + "." + seat, true);
  CHECK(j_of(all)["tree"]["sizes"]["flop"][0].count("add_allin") == 0);
  CHECK(SpotSetup::parse(all)->flag("opt.add_allin"));
  // Don't 3-bet per street (IP): canonical global when every street has it.
  const auto d = s.set_flag("opt.dont_3bet.river", true);
  CHECK(d && SpotSetup::parse(*d)->flag("opt.dont_3bet.river") && !SpotSetup::parse(*d)->flag("opt.dont_3bet.flop"));
  CHECK(j_of(*d)["tree"]["dont_3bet"] == false);
  CHECK(api::check_spot(*d).status.ok());
  std::string d3 = *d;
  for (const char* st : {"flop", "turn"}) d3 = *SpotSetup::parse(d3)->set_flag(std::string("opt.dont_3bet.") + st, true);
  CHECK(j_of(d3)["tree"]["dont_3bet"] == true && j_of(d3)["tree"]["sizes"]["river"][1].count("dont_3bet") == 0);
}

TEST(app_tree_setup_l3_structure) {
  // The tab's rows come from these: streets in order, seats with their position names and box controls.
  const SpotSetup s = default_setup();
  const auto st = SpotSetup::streets();
  CHECK(st.size() == 3 && st[0].id == "flop" && st[2].title == "River");
  CHECK(s.seat_count() == 2 && s.seat_role(0) == "OOP" && s.seat_role(1) == "IP");
  CHECK(SpotSetup::seat_key(1) == "ip" && s.seat_label(0) == "OOP (BB)");
  CHECK(!s.has_donk(0, 0) && s.has_donk(0, 1) && !s.has_donk(1, 2));
  CHECK(!s.has_dont_3bet(0) && s.has_dont_3bet(1));
}

TEST(app_tree_setup_l3_clear_and_tree_of) {
  const SpotSetup s = default_setup();
  const auto c = s.clear_sizes();
  CHECK(c);
  const SpotSetup sc = *SpotSetup::parse(*c);
  for (const char* id : {"size.flop.oop.bet", "size.flop.ip.bet", "size.turn.ip.raise", "size.river.oop.bet"})
    CHECK(sc.value(id).empty());
  // The tree of a 3-bet pot on this spot's seats, board and ranges.
  const auto other = SpotSetup::parse(builtin_spot_json(builtin_setups()[2], "AhKh7s"));
  CHECK(other && other->seat_id(0) == "SB");
  const auto t = s.with_tree_of(*other);
  CHECK(t);
  const SpotSetup st = *SpotSetup::parse(*t);
  CHECK(st.seat_id(0) == "BB" && st.value("board") == "QsJh2h" && st.value("pot") == "55");
  CHECK(st.value("size.flop.oop.bet") == "33, 75" && st.value("size.river.ip.bet") == "75, a");
  CHECK(j_of(*t)["tree"]["sizes"]["flop"][0]["seat"] == "BB");
  CHECK(api::check_spot(*t).status.ok());
  CHECK(s.edit_counts().added == 0);
  json j = j_of(*t);
  j["tree"]["edits"] = json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "B18"}}});
  CHECK(SpotSetup::parse(j.dump())->edit_counts().removed == 1);
}
