// UA1 stage 2 (docs/design/unified_app.md §3.1-§3.4, docs/design/ua1.md §2): the app side of the unified browser.
// * The flag split: the document keeps its kind, the Browser follows the node (live_seats.hpp, the seat strip's
//   street, the flop root panel).
// * The live-seat adapter: two-seat panels, data buttons, the vs-frequency box and Compare Nodes at a postflop node
//   of an N-seat solution.
// * 3-card flop picking through the BrowserModel (the picker's slots, typed cards, random and last flop, ⌘ arrows)
//   over a real MC10 blueprint (synthetic buckets, one iteration), and the missing-abstraction state with
//   Workspace::reopen_with_abstraction ("Find abstraction file…").
#include <array>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>

#include "app/app_model.hpp"
#include "app/browser_model.hpp"
#include "app/card_nav.hpp"
#include "app/compare_nodes.hpp"
#include "app/file_io.hpp"
#include "app/live_seats.hpp"
#include "app/pk_combo.hpp"
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "app/runouts_model.hpp"
#include "app/spot_document.hpp"
#include "app/spot_selector.hpp"
#include "app/views.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;

namespace {

int C(const char* s) { return *parse_card(s); }
constexpr size_t N = size_t(api::kNumCombos);

// A 6-max postflop decision: BB (seat 1) to act against BTN (seat 5); the other seats folded preflop (their rows
// keep the reach they folded with, as the engine sends them).
api::NodeView six_seat_flop() {
  api::NodeView v;
  const char* names[] = {"UTG", "BB", "HJ", "CO", "SB", "BTN"};
  for (int s = 0; s < 6; ++s) v.seats.push_back({s, names[s], names[s]});
  v.live_seats = {1, 5};
  v.header.path = "F/F/F/R250/F/C/DQsJh2h";
  v.header.kind = api::NodeKind::kDecision;
  v.header.street = api::Street::kFlop;
  v.header.board = {C("Qs"), C("Jh"), C("2h")};
  v.header.actor = 1;
  v.header.pot = 550;
  v.header.stacks = {10000, 9750, 10000, 10000, 9950, 9750};
  v.header.committed = {0, 250, 0, 0, 50, 250};
  api::Action x, b;
  x.kind = api::ActionKind::kCheck;
  x.label = x.token = "X";
  x.seat = 1;
  b.kind = api::ActionKind::kBet;
  b.label = "Bet 180";
  b.token = "B180";
  b.seat = 1;
  v.header.actions = {x, b};
  v.reach.assign(6 * N, 0.f);
  v.present.assign(6 * N, 0);
  const CardMask board = board_mask(v.header.board);
  for (int s = 0; s < 6; ++s)
    for (size_t c = 0; c < N; ++c) {
      if (combo_mask(int(c)) & board) continue;
      v.reach[size_t(s) * N + c] = s == 1 || s == 5 ? 0.5f : 0.9f;  // folded seats: a big "range" that must not count
      v.present[size_t(s) * N + c] = 1;
    }
  v.strategy.assign(2 * N, 0.5f);
  v.seat_combos = {0, 400, 0, 0, 0, 300};
  v.seat_ev = {0, 120, 0, 0, 0, 430};
  v.seat_equity = {0, 0.45, 0, 0, 0, 0.55};
  v.iteration = v.values_iteration = 10;
  v.values_estimated = true;
  v.flags.abstracted = true;
  v.flags.runouts = true;
  v.bucket.assign(N, 3);
  return v;
}

// A save (Standard unless `mode`) of one iteration of `spot_file` (a gs.spotdoc/2 example) with `extra` engine options and the
// spot edited by `edit`. Empty on success, else what failed.
std::string make_solution(const fs::path& spot_file, const nlohmann::json& extra, const fs::path& out,
                          const std::function<void(nlohmann::json&)>& edit = {},
                          api::SaveMode mode = api::SaveMode::kStandard) {
  api::Status st;
  const auto doc = load_spot_document(spot_file, &st);
  if (!doc || !doc->engine) return "no document";
  nlohmann::json o = nlohmann::json::parse(doc->engine->options_json, nullptr, false);
  if (!o.is_object()) o = nlohmann::json::object();
  o.update(extra);
  o["tables_dir"] = test::source_path("tests/data/equity");  // the test equity tables (as the gate)
  nlohmann::json spot = nlohmann::json::parse(doc->spot_json);
  if (edit) edit(spot);
  api::EngineOptions eo;
  eo.engine_id = doc->engine->engine_id;
  eo.engine_json = o.dump();
  JobRef job(api::job_create(eo.engine_id, st), gs_api_job_release);
  if (!job) return st.message;
  auto wait_for = [&](std::initializer_list<api::JobState> want) {
    api::Progress p = job->progress(0);
    for (int i = 0; i < 600; ++i) {
      for (auto w : want)
        if (p.state == w) return p;
      if (p.state == api::JobState::kFailed) return p;
      p = job->wait_progress(p.seq, 100, 0);
    }
    return p;
  };
  if (st = job->build(spot.dump(), eo); !st.ok()) return "build: " + st.message;
  api::Progress p = wait_for({api::JobState::kReady});
  if (p.state != api::JobState::kReady) return "build: " + p.error.message;
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 1;
  if (st = job->go(t); !st.ok()) return "go: " + st.message;
  p = wait_for({api::JobState::kFinished, api::JobState::kStopped});
  if (p.state != api::JobState::kFinished && p.state != api::JobState::kStopped) return "go: " + p.error.message;
  const api::SaveResult r = job->save(out.string(), mode);
  return r.status.ok() ? std::string() : "save: " + r.status.message;
}

const nlohmann::json kBlueprintOpts = {{"traversals_per_iteration", 2048},
                                       {"value_deals", 2048},
                                       {"metric_deals", 2048},
                                       {"showdown", "dealt"},
                                       {"abstraction", {{"fingerprint", "synthetic:mod:8,8,8"}}},
                                       {"buckets", {{"flop", 8}, {"turn", 8}, {"river", 8}}}};

// The same file with an abstraction nobody has: the header rewritten, the sections copied byte for byte.
void rewrite_abstraction(const fs::path& in, const fs::path& out) {
  const gs::solfile::FileInfo fi = gs::solfile::read_container(in.string(), [](const std::string&) { return true; });
  nlohmann::json h = nlohmann::json::parse(fi.header_text);
  h.erase("sections");
  h["abstraction"]["fingerprint"] = "sha256:" + std::string(64, 'e');
  h["abstraction"]["file_hint"] = "ua1_nowhere.gsabs";
  std::vector<gs::solfile::ContainerSection> secs;
  for (const gs::solfile::SectionRef& s : fi.sections)
    secs.push_back({s.name, s.codec, s.street, gs::solfile::read_section(fi, s), s.required});
  std::ofstream o(out, std::ios::binary);
  o << gs::solfile::container_bytes(gs::solfile::json::parse(h.dump()), secs);
}

AppPaths paths_in(const test::TempDir& tmp) {
  AppPaths p = AppPaths::under(tmp / "config");
  p.templates_dir = test::source_path("schemas/examples");
  return p;
}
bool tick_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}
bool settled(Workspace& w, ManualPoster& ui) {
  return tick_until(w, ui, 30, [&] { return w.browser().snapshot() && !w.browser().loading(); });
}

}  // namespace

// §3.1: the node's street, not the document's kind; the flop root is a preflop node; the badge.
TEST(app_ua1_node_street_and_badge) {
  api::NodeView v = six_seat_flop();
  CHECK(postflop_node(v) && !flop_root_node(v));
  CHECK(node_badge(v) == "≈ abstracted · ≈ estimates (sampled)");
  api::NodeView root;
  root.seats = v.seats;
  root.header.kind = api::NodeKind::kChance;
  root.header.street = api::Street::kPreflop;
  root.live_seats = {1, 5};
  CHECK(flop_root_node(root) && !postflop_node(root));
  CHECK(panel_seats(root).size() == 6);  // the flop root lists every seat (the strip names the two going on)
  api::NodeView pre = root;
  pre.header.kind = api::NodeKind::kDecision;
  pre.live_seats.clear();
  CHECK(!postflop_node(pre) && !flop_root_node(pre) && node_badge(pre).empty());
  api::NodeView err = v;
  err.status = {api::Code::kNotFound, "x", ""};
  CHECK(!postflop_node(err) && node_badge(err).empty());
  CHECK(std::string(street_word(api::Street::kTurn)) == "Turn");
}

// §3.2: one adapter maps the six seats to the two live ones for the heads-up consumers.
TEST(app_ua1_live_seat_adapter) {
  const api::NodeView v = six_seat_flop();
  CHECK(has_live_pair(v));
  CHECK(panel_seats(v) == (std::vector<int>{1, 5}));
  CHECK(live_row(v, 1) == 0 && live_row(v, 5) == 1 && live_row(v, 0) == -1);
  const api::NodeView w = two_seat_view(v);
  CHECK(w.seats.size() == 2 && w.seats[0].index == 1 && w.seats[1].index == 5 && w.header.actor == 0);
  // A heads-up view is not mapped.
  api::NodeView hu = v;
  hu.seats.resize(2);
  hu.seats[0] = {0, "OOP", "OOP"};
  hu.seats[1] = {1, "IP", "IP"};
  hu.live_seats = {0, 1};
  CHECK(!has_live_pair(hu) && panel_seats(hu) == (std::vector<int>{0, 1}) && live_row(hu, 1) == 1);
  // MC14: two seats left in a three-way pot (after a postflop fold) are no heads-up pot: no pair form, every seat
  // listed, the views unmapped, and the badge says so.
  api::NodeView pot3 = v;
  pot3.flags.pot_players = 3;
  CHECK(!has_live_pair(pot3) && panel_seats(pot3).size() == 6 && two_seat_view(pot3).seats.size() == 6);
  CHECK(live_row(pot3, 5) == 5 && node_badge(pot3).find("3-way pot") != std::string::npos);
  CHECK(node_badge(v).find("3-way") == std::string::npos);

  // The node panel lists the two live seats, BB (acting) then BTN, with their values; stacks the same two.
  NumberFormat f;
  const NodeValues nv = node_values(&v, f, 1, true);
  CHECK_EQ(nv.seats.size(), size_t(2));
  CHECK(nv.seats[0].name.find("BB") != std::string::npos && nv.seats[0].acting && nv.seats[0].shown);
  CHECK(nv.seats[1].name.find("BTN") != std::string::npos && !nv.seats[1].acting);
  CHECK(nv.seats[0].equity == NumberFormat::percent(0.45) && nv.state == ValuesState::kEstimated);
  CHECK(nv.stacks_line.find("UTG") == std::string::npos && nv.stacks_line.find("BTN") != std::string::npos);
  // The data buttons: one row per live seat, keeping the solution's seat numbers in their ids.
  const std::vector<int> only = panel_seats(v);
  const DataButtons d = data_buttons(ViewState{}, v.seats, v.header.actor, Platform::kMac, &only);
  CHECK(d.seats.size() == 2 && d.seats[0].seat == 1 && d.seats[1].seat == 5);
  CHECK(d.seats[1].buttons.front().id.ends_with(":5"));
  // The vs-frequency box: the folded seats' rows must not count as opponents. Against the two-seat view by hand it
  // gives the same numbers.
  const ActionPalette pal;
  const FreqBoxModel a = combo_vs_frequencies(v, 0, -1, f, pal, BandOrder::kEngine);
  const FreqBoxModel b = combo_vs_frequencies(w, 0, -1, f, pal, BandOrder::kEngine);
  CHECK(a.has_data == b.has_data && a.rows.size() == b.rows.size() && a.subtitle == b.subtitle);
  // Compare Nodes compares the two live seats.
  CompareNodesModel cmp;
  cmp.set_nodes(v, v, "Before", "After");
  CHECK(cmp.valid() && cmp.seat_labels().size() == 2 && cmp.seat_deltas().size() == 2);
  CHECK(cmp.before().header.actor == 0 && cmp.after().seats[1].index == 5);
  // The Range Explorer and the graph list the two live seats; per-seat filter masks of all six are narrowed.
  const RangeExplorer x = range_explorer(&v, ExplorerInput{});
  CHECK(x.seat_names == (std::vector<std::string>{"BB", "BTN"}));
  GraphInput gi;
  std::vector<std::vector<uint8_t>> masks(6, std::vector<uint8_t>(N, 1));
  masks[5].assign(N, 0);  // BTN filtered out entirely
  gi.filter = &masks;
  const RangeGraph g = range_graph(&v, gi);
  CHECK(g.seats.size() == 2 && g.seats[0].name == "BB" && g.seats[1].name == "BTN");
}

// Review fix: the card picker's seat metrics before the runout report arrives use the report's rows (the live pair
// [OOP, IP]), so a choice made then keeps its seat once the report loads. Before the fix it listed all six seats
// with solution seat numbers: "ev:0" (SB, here UTG) became BB's EV, "ev:5" (BTN) became Off.
TEST(app_ua1_runout_seat_choices_before_report) {
  const api::NodeView v = six_seat_flop();
  const std::vector<RunoutMetricChoice> pre = runout_seat_choices(v);
  CHECK_EQ(pre.size(), size_t(6));  // eq / ev / combos of BB and BTN
  api::RunoutReport rep;
  rep.status = {};
  rep.target_kind = api::NodeKind::kChance;
  rep.seats = api::live_seat_view(v).seats;  // what runouts() puts in a report at this node
  const std::vector<RunoutMetricChoice> after = runout_metric_choices(rep, NumberFormat{}, BandOrder::kEngine);
  CHECK(pre == after);
  for (const RunoutMetricChoice& c : pre) CHECK(c.index == 0 || c.index == 1);
  bool ev_btn = false;
  for (const RunoutMetricChoice& c : pre) ev_btn |= c.id == "ev:1" && c.label == "EV BTN";
  CHECK(ev_btn);
  // A heads-up node keeps both seats as they are.
  api::NodeView hu = v;
  hu.seats = {{0, "OOP", "OOP"}, {1, "IP", "IP"}};
  hu.live_seats = {0, 1};
  const std::vector<RunoutMetricChoice> h = runout_seat_choices(hu);
  CHECK(h.size() == 6 && h[0].id == "eq:0" && h[0].label == "Eq OOP" && h[5].id == "combos:1");
}

// §3.4: the bucket id in the combo detail at a blueprint postflop decision.
TEST(app_ua1_combo_table_bucket) {
  api::NodeView v = six_seat_flop();
  v.bucket[size_t(combo_index(C("As"), C("Ks")))] = 7;
  ComboTableOptions o;
  const ComboTable t = combo_table(v, 1, 0 /* AA */, o);
  CHECK(!t.columns.empty() && t.columns.back() == "Bucket");
  CHECK(t.class_row.values.size() == t.columns.size() && t.class_row.values.back().empty());
  for (const auto& r : t.rows) CHECK(r.values.size() == t.columns.size());
  bool saw3 = false;
  for (const auto& r : t.rows) saw3 |= r.values.back() == "3";
  CHECK(saw3);
  v.bucket.clear();
  const ComboTable t2 = combo_table(v, 1, 0, o);
  CHECK(t2.columns.back() != "Bucket");
}

// §3.1: the seat strip names the street; after the flop the two live seats are marked, the folded ones dimmed.
TEST(app_ua1_seat_strip_streets) {
  api::NodeView v = six_seat_flop();
  api::NodeHeaderVec line;
  auto h = [](const std::string& path, int actor, api::ActionKind k, api::Street st) {
    api::NodeHeader x;
    x.path = path;
    x.kind = api::NodeKind::kDecision;
    x.street = st;
    x.actor = actor;
    api::Action a;
    a.kind = k;
    a.label = k == api::ActionKind::kFold ? "Fold" : k == api::ActionKind::kCall ? "Call" : "Raise";
    a.street_to = 250;
    x.actions = {a};
    x.taken = 0;
    return x;
  };
  // UTG, HJ, CO fold; BTN raises; SB folds; BB calls (positions: the seat ids of six_seat_flop()).
  line.push_back(h("-", 0, api::ActionKind::kFold, api::Street::kPreflop));
  line.push_back(h("F", 2, api::ActionKind::kFold, api::Street::kPreflop));
  line.push_back(h("F/F", 3, api::ActionKind::kFold, api::Street::kPreflop));
  line.push_back(h("F/F/F", 5, api::ActionKind::kRaise, api::Street::kPreflop));
  line.push_back(h("F/F/F/R250", 4, api::ActionKind::kFold, api::Street::kPreflop));
  line.push_back(h("F/F/F/R250/F", 1, api::ActionKind::kCall, api::Street::kPreflop));
  api::NodeHeader root;
  root.path = "F/F/F/R250/F/C";
  root.kind = api::NodeKind::kChance;
  root.street = api::Street::kPreflop;
  line.push_back(root);
  line.push_back(v.header);
  const SeatStrip s = build_seat_strip(line, v, ViewState{}, 100);
  CHECK(s.state == "Flop: BB to act");
  int live = 0, folded = 0;
  for (const auto& c : s.seats) {
    live += c.live;
    folded += c.state == SeatChip::State::kFolded;
    if (c.live) CHECK(c.seat == 1 || c.seat == 5);
  }
  CHECK(live == 2 && folded == 4);
  // A turn deal: "Turn: …" (the old strip said "Flop:" at every chance node).
  api::NodeView turn = v;
  turn.header.kind = api::NodeKind::kChance;
  turn.header.actor = -1;
  turn.header.path = v.header.path + "/X/X";
  line.back().taken = 0;
  line.push_back(turn.header);
  CHECK(build_seat_strip(line, turn, ViewState{}, 100).state.starts_with("Turn: "));
  turn.header.street = api::Street::kTurn;
  CHECK(build_seat_strip(line, turn, ViewState{}, 100).state.starts_with("River: "));
  // The flop root itself.
  api::NodeView r = v;
  r.header = root;
  line.resize(7);
  const SeatStrip rs = build_seat_strip(line, r, ViewState{}, 100);
  CHECK(rs.state == "Flop: BB vs BTN");
  for (const auto& c : rs.seats) CHECK(!c.live);  // not a postflop node yet
}

// §3.3, §3.4: what the strip offers at a flop root.
TEST(app_ua1_flop_root_panel) {
  api::NodeView r;
  r.header.kind = api::NodeKind::kChance;
  r.header.street = api::Street::kPreflop;
  r.flags.postflop = api::PostflopState::kAvailable;
  r.flags.postflop_available = true;
  CHECK(flop_root_panel(r).kind == FlopRootPanel::Kind::kDeal);
  r.flags = {};
  r.flags.postflop = api::PostflopState::kMultiway;
  r.flags.postflop_reason = "multiway: ends at equity";
  CHECK(flop_root_panel(r).kind == FlopRootPanel::Kind::kNoFlop && flop_root_panel(r).text == "Multiway: ends at equity");
  r.flags.postflop = api::PostflopState::kNoPostflop;
  r.flags.postflop_reason = "this solution has no postflop";
  CHECK(flop_root_panel(r).text == "This solution has no postflop");
  r.flags.postflop = api::PostflopState::kAbstractionMissing;
  r.flags.postflop_reason = "abstraction missing";
  CHECK(flop_root_panel(r).kind == FlopRootPanel::Kind::kAbstractionMissing);
  CHECK(flop_root_panel(r).text.starts_with("Abstraction missing"));
  api::NodeView d = six_seat_flop();
  CHECK(flop_root_panel(d).kind == FlopRootPanel::Kind::kNone);
}

// §3.3 "random flop": the 1,755 classes, weighted by size.
TEST(app_ua1_flop_classes_and_random_flop) {
  const auto& classes = flop_classes();
  CHECK_EQ(classes.size(), size_t(1755));
  int total = 0;
  std::set<std::string> steps;
  for (const auto& f : classes) {
    total += f.count;
    CHECK(f.cards[0] > f.cards[1] && f.cards[1] > f.cards[2]);
    CHECK(card_suit(f.cards[0]) == 3);  // the high card is a spade
    steps.insert(*flop_step(f.cards));
  }
  CHECK_EQ(total, 22100);
  CHECK(steps.count("DAsKsQs") == 1 && steps.count("DAsAhAd") == 1 && steps.count("DQsJh2d") == 1);
  CHECK(steps.count("DQsJh2h") == 1);  // two hearts below a spade
  // Deterministic per seed; dead cards are respected.
  CHECK(random_flop(7) == random_flop(7));
  int differ = 0;
  for (uint64_t s = 0; s < 20; ++s) differ += random_flop(s) != random_flop(s + 100);
  CHECK(differ > 10);
  CardMask dead = 0;
  for (int c = 0; c < 49; ++c) dead |= CardMask{1} << c;  // Ad Ah As live: the one flop left
  CHECK(random_flop(3, dead) == (std::array<int, 3>{C("As"), C("Ah"), C("Ad")}));
  CardMask all = ~CardMask{0};
  CHECK(!random_flop(3, all));
}

// §3.3 over a real blueprint (HU, synthetic buckets): the flop root offers the flop; the picker's three slots, typed
// cards, ⌘ arrows on one flop card, random and last flop; postflop nodes with flags; runouts gated by the node.
TEST(app_ua1_blueprint_flop_picking) {
  const test::SmallOpenValueBudget values;  // the opened file's values: 16,384 deals a node, no time cap
  test::TempDir tmp("ua1_pick");
  const fs::path bp = tmp / "hu_bp.isol";
  const std::string made = make_solution(test::source_path("schemas/examples/v2/hu_100bb_blueprint.ispot"),
                                         kBlueprintOpts, bp);
  if (!made.empty()) std::fprintf(stderr, "make: %s\n", made.c_str());
  CHECK(made.empty());
  if (!made.empty()) return;
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();
  api::Status err;
  Workspace* w = app.open(bp, &err);
  CHECK(w && err.ok());
  if (!w) return;
  CHECK(w->preflop() && w->seat_count() == 2);
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settled(*w, ui));
  BrowserModel& b = w->browser();
  CHECK(!postflop_node(b.snapshot()->node()));
  CHECK(!w->supports_runouts());  // a preflop node of a blueprint: no runouts (the capability is true)
  CHECK(!w->can("nav.random_flop") && !w->can("file.find_abstraction"));

  // The flop root (SB completes, BB checks).
  b.go_to("C/X");
  CHECK(settled(*w, ui));
  CHECK(b.at_flop_root() && b.flop_root() == std::optional<std::string>("C/X"));
  CHECK(b.snapshot()->node().flags.postflop == api::PostflopState::kAvailable);
  CHECK(flop_root_panel(b.snapshot()->node()).kind == FlopRootPanel::Kind::kDeal);
  CHECK(w->can("nav.random_flop") && !w->can("nav.last_flop") && w->can("nav.choose_card"));
  // The picker: three slots; a picked card again leaves its slot; the third pick deals the flop.
  CHECK(b.choose_card_target() == std::optional<std::string>("C/X"));
  b.open_chance_pick("C/X");
  CHECK(b.chance_pick() && b.chance_pick()->flop() && b.chance_pick()->title == "Flop");
  CHECK(tick_until(*w, ui, 10, [&] { return b.chance_pick() && !b.chance_pick()->loading; }));
  CHECK(b.chance_pick()->view.status.ok() && b.chance_pick()->view.cards_per_deal == 3);
  CHECK(b.pick_card(C("2h")) && b.chance_pick()->slots.size() == 1);
  CHECK(b.pick_card(C("Qs")) && b.pick_card(C("Qs")) && b.chance_pick()->slots.size() == 1);  // in, then out
  CHECK(b.pick_card(C("Qs")) && b.chance_pick()->slots.size() == 2);
  CHECK(b.pick_card(C("Jh")));
  CHECK(!b.chance_pick());  // dealt: the pick closes with the navigation
  CHECK(b.path() == "C/X/DQsJh2h");
  CHECK(settled(*w, ui));
  const api::NodeView& f = b.snapshot()->node();
  CHECK(f.status.ok() && f.header.path == "C/X/DQsJh2h" && postflop_node(f));
  CHECK(f.flags.abstracted && f.flags.runouts && f.header.board.size() == 3);
  CHECK(b.last_flop().has_value() && w->can("nav.last_flop"));
  CHECK(w->supports_runouts());
  CHECK(node_badge(f).find("≈ abstracted") != std::string::npos);
  // The line shows the flop box with its three cards; the board chips point at it.
  const auto boxes = b.line_boxes();
  bool flop_box = false;
  for (const auto& x : boxes)
    if (x.kind == LineBox::Kind::kChance && x.title == "FLOP") flop_box = x.cards.size() == 3;
  CHECK(flop_box);
  for (const int bx : board_card_boxes(std::vector<int>(f.header.board.begin(), f.header.board.end()), boxes))
    CHECK(bx >= 0);

  // ⌘↑ moves the lowest flop card; the next ⌘↑ keeps moving the same card.
  CHECK(b.can_move_card(CardMove::kRankUp, false));
  b.move_card(CardMove::kRankUp, false);
  CHECK(b.path() == "C/X/DQsJh3h");
  b.move_card(CardMove::kRankUp, false);
  CHECK(b.path() == "C/X/DQsJh4h");
  CHECK(settled(*w, ui) && b.snapshot()->node().header.path == "C/X/DQsJh4h");
  // A click on the first flop card: the other two stay picked, one pick replaces it.
  b.open_chance_pick("C/X", 0);
  CHECK(b.chance_pick() && b.chance_pick()->slots == (std::vector<int>{C("Jh"), C("4h")}));
  CHECK(b.pick_card(C("Kd")));
  CHECK(b.path() == "C/X/DKdJh4h");
  CHECK(settled(*w, ui));
  // Last flop and a random flop from a postflop node (the flop root above it).
  CHECK(b.deal_last_flop() && b.path() == "C/X/DKdJh4h");
  w->set_flop_seed(11);
  CHECK(w->perform("nav.random_flop").ok());
  CHECK(b.path().starts_with("C/X/D") && b.path().size() == std::string("C/X/DQsJh2h").size());
  const std::string random_path = b.path();
  w->set_flop_seed(11);
  CHECK(w->perform("nav.random_flop").ok() && b.path() == random_path);
  CHECK(settled(*w, ui) && b.snapshot()->node().status.ok());
  // Typed at the flop root: the cards fill the slots.
  b.go_to("C/X");
  CHECK(settled(*w, ui));
  CHECK(b.deal_typed_card(C("Ah")) && b.chance_pick() && b.chance_pick()->slots.size() == 1);
  CHECK(b.deal_typed_card(C("7c")) && b.deal_typed_card(C("7d")));
  CHECK(b.path() == "C/X/DAh7d7c");
  CHECK(settled(*w, ui));
  // A flop typed into the node field.
  CHECK(b.go_to_input("C/X/D2c3c4c"));
  CHECK(settled(*w, ui) && b.snapshot()->node().header.path == "C/X/D4c3c2c");
  // Down to the turn: runouts and a one-card picker; ⇧⌘ arrows move the flop card.
  const auto& acts = b.snapshot()->node().header.actions;
  CHECK(!acts.empty());
  b.go_to("C/X/DAh7d7c/X/X");
  CHECK(settled(*w, ui));
  CHECK(b.at_chance_node() && !b.at_flop_root() && postflop_node(b.snapshot()->node()));
  b.open_chance_pick(b.path());
  CHECK(b.chance_pick() && !b.chance_pick()->flop());
  CHECK(b.pick_card(C("8s")) && b.path() == "C/X/DAh7d7c/X/X/D8s");
  CHECK(settled(*w, ui));
  b.move_card(CardMove::kRankUp, true);  // the outer card is the flop's (lowest) card: 7c -> 8c
  CHECK(b.path() == "C/X/DAh8c7d/X/X/D8s");
  CHECK(settled(*w, ui));
  app.close_window(w);
}

// §3.2 at a 6-max blueprint's heads-up flop: the panels list BB and BTN, the vs box and Compare use the two live seats.
TEST(app_ua1_six_max_blueprint_panels) {
  test::TempDir tmp("ua1_six");
  const fs::path bp = tmp / "six_bp.isol";
  const std::string made = make_solution(
      test::source_path("schemas/examples/v2/6max_100bb_blueprint.ispot"), kBlueprintOpts, bp, [](nlohmann::json& s) {
        nlohmann::json& e = s["tree"]["postflop"][0]["tree"];  // one size a street keeps the 49 roots small
        for (const char* st : {"flop", "turn", "river"})
          for (nlohmann::json& r : e["sizes"][st]) {
            r["bet"] = std::string(st) == "flop" ? "50" : "75";
            r["raise"] = "3x";
          }
        e["raise_cap"] = {1, 1, 1};
      });
  if (!made.empty()) std::fprintf(stderr, "make: %s\n", made.c_str());
  CHECK(made.empty());
  if (!made.empty()) return;
  api::Status st;
  SolutionRef sol = adopt_solution(api::solution_open(bp.string(), api::kLoadBrowseOnly, st));
  CHECK(st.ok() && sol);
  if (!sol) return;
  api::NodeQuery q;
  q.path = "F/F/F/R250/F/C";
  q.fields = api::kStrategy | api::kReach;
  const api::NavResult root = sol->navigate(q);
  CHECK(root.status.ok() && flop_root_node(root.node) && root.node.flags.postflop_available);
  CHECK(flop_root_panel(root.node).kind == FlopRootPanel::Kind::kDeal);
  q.path = "F/F/F/R250/F/C/DQsJh2h";
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
  const api::NavResult fr = sol->navigate(q);
  CHECK(fr.status.ok() && fr.node.seats.size() == 6 && fr.node.live_seats == (api::I32Vec{1, 5}));
  CHECK(panel_seats(fr.node) == (std::vector<int>{1, 5}));
  NumberFormat f;
  const NodeValues nv = node_values(&fr.node, f, fr.node.header.actor, true, Platform::kMac, fr.line);
  CHECK_EQ(nv.seats.size(), size_t(2));
  CHECK(nv.seats[0].acting && !nv.seats[0].equity.empty() && !nv.seats[1].equity.empty());
  CompareNodesModel cmp;
  cmp.set_nodes(fr.node, fr.node, "a", "b");
  CHECK(cmp.seat_labels().size() == 2);
  // The runout report of the turn below (the engine maps it to two seats too).
  api::RunoutQuery rq;
  rq.path_template = "F/F/F/R250/F/C/DQsJh2h/X/X/D*";
  rq.fields = api::kStrategy;
  const api::RunoutReport rep = sol->runouts(rq);
  CHECK(rep.status.ok() && rep.seats.size() == 2);
  CHECK(runout_template_for("F/F/F/R250/F/C/DQsJh2h/X", api::NodeKind::kDecision) == std::nullopt);  // a flop
}

// §3.4: the abstraction file is missing. Preflop browses; the flop root says so; Find Abstraction File reopens the
// solution with the chosen file and comes back to the same node (here with a file that is not the abstraction, so
// the state stays, with the reason).
TEST(app_ua1_missing_abstraction) {
  test::TempDir tmp("ua1_missing");
  const fs::path bp = tmp / "hu_bp.isol", moved = tmp / "hu_bp_missing.isol";
  const std::string made = make_solution(test::source_path("schemas/examples/v2/hu_100bb_blueprint.ispot"),
                                         kBlueprintOpts, bp);
  CHECK(made.empty());
  if (!made.empty()) return;
  rewrite_abstraction(bp, moved);
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();
  api::Status err;
  Workspace* w = app.open(moved, &err);
  CHECK(w && err.ok());
  if (!w) return;
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settled(*w, ui));
  CHECK(!w->loader().probe().abstraction_available);
  CHECK(w->can("file.find_abstraction"));
  BrowserModel& b = w->browser();
  CHECK(b.snapshot()->node().status.ok() && !b.snapshot()->node().strategy.empty());  // preflop browses
  b.go_to("C/X");
  CHECK(settled(*w, ui));
  const api::NodeView& r = b.snapshot()->node();
  CHECK(r.flags.postflop == api::PostflopState::kAbstractionMissing);
  CHECK(flop_root_panel(r).kind == FlopRootPanel::Kind::kAbstractionMissing);
  CHECK(!w->can("nav.random_flop"));
  // The picker says why and deals nothing.
  b.open_chance_pick("C/X");
  CHECK(tick_until(*w, ui, 10, [&] { return b.chance_pick() && !b.chance_pick()->loading; }));
  CHECK(b.chance_pick()->title == "Flop: abstraction missing" && !b.pick_card(C("As")));
  CHECK(b.error().ok());  // not a navigation error
  b.close_chance_pick();
  // Find Abstraction File with the wrong file: the window reopens at C/X, still missing. The browser lets go of the
  // old solution at once (review fix: no second arena while the reopen runs, nothing stale to browse).
  CHECK(w->reopen_with_abstraction(bp).ok());
  CHECK(w->loader().abstraction_file() == bp.string() && w->abstraction_file() == bp);
  CHECK(w->browser().source() == nullptr && !b.snapshot());
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(tick_until(*w, ui, 30, [&] {
    return b.snapshot() && !b.loading() && b.snapshot()->node().header.path == "C/X";
  }));
  CHECK(b.snapshot()->node().flags.postflop == api::PostflopState::kAbstractionMissing);
  b.go_to("C/X/DQsJh2h");
  CHECK(tick_until(*w, ui, 30, [&] { return !b.loading(); }));
  CHECK(b.error().code == api::Code::kUnsupported && b.error().message.find(bp.filename().string()) != std::string::npos);
  // Review fix: parking and reloading keep the found file (the reload used to open without it).
  b.go_to("C/X");
  CHECK(settled(*w, ui));
  CHECK(w->can_park() && w->park(tmp / "park_cache").ok());
  CHECK(w->parked() && w->loader().phase() == SolutionLoader::Phase::kIdle);
  CHECK(w->reopen_with_abstraction(bp).code == api::Code::kBusy);  // parked: reload first
  CHECK(w->unpark().ok());
  CHECK(w->loader().abstraction_file() == bp.string() && w->abstraction_file() == bp);
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(tick_until(*w, ui, 30, [&] {
    return b.snapshot() && !b.loading() && b.snapshot()->node().header.path == "C/X";
  }));
  b.go_to("C/X/DQsJh2h");
  CHECK(tick_until(*w, ui, 30, [&] { return !b.loading(); }));
  CHECK(b.error().message.find(bp.filename().string()) != std::string::npos);  // the found file was tried again
  // Not in browse mode: refused.
  Workspace* n = app.new_window();
  CHECK(n && n->reopen_with_abstraction(bp).code == api::Code::kInvalidArgument);
  app.close_window(w);
}

// Review fix: the abstraction file found for a blueprint goes on with Continue Solving (the engine options name it as
// abstraction.file_hint with the file's own fingerprint). Here the found file is not a gs.abs/1 file, so the restore
// fails reading it; before the fix the trainer never saw it and failed on the saved options' abstraction instead.
// The continue also runs on the preflop engine (it used to restore on the window's HU job).
TEST(app_ua1_found_abstraction_continues) {
  test::TempDir tmp("ua1_found_continue");
  const fs::path bp = tmp / "hu_bp_full.isol", moved = tmp / "hu_bp_full_missing.isol";
  const std::string made = make_solution(test::source_path("schemas/examples/v2/hu_100bb_blueprint.ispot"),
                                         kBlueprintOpts, bp, {}, api::SaveMode::kFull);
  CHECK(made.empty());
  if (!made.empty()) return;
  rewrite_abstraction(bp, moved);
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");  // the preflop engine: nlhe_mccfr
  app.load();
  api::Status err;
  Workspace* w = app.open(moved, &err);
  CHECK(w && err.ok());
  if (!w) return;
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settled(*w, ui));
  CHECK(w->reopen_with_abstraction(bp).ok());
  CHECK(tick_until(*w, ui, 30, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settled(*w, ui));
  CHECK(w->can_continue_solution());
  const Outcome o = w->continue_solution();
  CHECK(o.ok());
  if (!o.ok()) std::fprintf(stderr, "continue: kind %d, %s\n", int(o.kind), o.status.message.c_str());
  CHECK(tick_until(*w, ui, 60, [&] { return w->job().state() == api::JobState::kFailed; }));
  CHECK(w->job().engine_id() == "nlhe_mccfr");  // the file's spot picks the engine
  const std::string why = w->job().progress().error.message;
  if (why.find("not a gs.abs file") == std::string::npos) std::fprintf(stderr, "continue failed with: %s\n", why.c_str());
  CHECK(why.find("not a gs.abs file") != std::string::npos);
  CHECK(w->abstraction_file() == bp);  // the window keeps it (a later park cache reloads with it)
  app.close_window(w);
}

// The C7 fixtures carry flags and live seats (gui_contracts.md §4.15); a heads-up node needs no mapping.
TEST(app_ua1_fixture_flags) {
  const api::NodeView v = test::load_nav("nav_X_B18_C_D8d").node;
  CHECK(v.status.ok() && v.flags.runouts && v.flags.locks && !v.flags.abstracted);
  CHECK(v.flags.postflop == api::PostflopState::kNone && v.live_seats == (api::I32Vec{0, 1}));
  CHECK(postflop_node(v) && !has_live_pair(v) && panel_seats(v) == (std::vector<int>{0, 1}));
  CHECK(node_badge(v).empty() && flop_root_panel(v).kind == FlopRootPanel::Kind::kNone);
}
