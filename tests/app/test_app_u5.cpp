// U5 C3' app core tests: Save Full, Save As of opened solutions, Continue Solving (cpu & stub),
// DeepLinkRouter (isolver://open & isolver://solve, SolutionID resolution surviving moved library folder),
// Favorites (node + spot + rename/remove), LibraryModel (Store, search, grouping, tags, spots without
// solution, old-version "Made by an older version" listing), and SolverRegistry (one-solving-job + parking).
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#include "app/app_model.hpp"
#include "app/deep_link.hpp"
#include "app/file_io.hpp"
#include "app/library_model.hpp"
#include "app/solution_sheet.hpp"
#include "app/solver_registry.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;

namespace {

SpotDocument small_river_spot() {
  using nlohmann::json;
  json sizes = json::array({{{"seat", "BB"}, {"bet", "50"}, {"raise", ""}},
                            {{"seat", "BTN"}, {"bet", "50"}, {"raise", ""}}});
  json spot = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "nlhe"}, {"bb", 10}, {"rake", {{"pct", 0}, {"cap", nullptr}}}, {"chip_unit", 1}}},
      {"seats", json::array({{{"id", "BB"}, {"stack", 200}, {"committed", 50}, {"range", "AA,KK,QQ,AKs"}},
                             {{"id", "BTN"}, {"stack", 200}, {"committed", 50}, {"range", "AA,KK,JJ,AQs"}}})},
      {"start", {{"street", "river"}, {"board", "QsJh2h8d3c"}, {"pot", 100}}},
      {"tree",
       {{"kind", "sizes"},
        {"syntax", "pio"},
        {"sizes", {{"river", sizes}}},
        {"add_allin_spr", 1.5},
        {"force_allin_spr", 0.15},
        {"merging", 0.1},
        {"cap_mode", "nl"},
        {"edits", json::array()}}}};
  SpotDocument d;
  d.name = "SmallRiver";
  d.spot_json = spot.dump();
  SpotDocument::Engine e;
  e.engine_id = "hu_postflop";
  e.options_json = R"({"backend":"cpu","isomorphism":true})";
  d.engine = e;
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 8;
  d.targets = t;
  return d;
}

bool wait_workspace(Workspace& w, ManualPoster& ui, const std::function<bool()>& pred, int secs = 20) {
  return test::wait_until(secs, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}

bool wait_library(LibraryModel& lib, ManualPoster& ui, const std::function<bool()>& pred, int secs = 10) {
  return test::wait_until(secs, [&] {
    ui.drain();
    return lib.idle() && pred();
  });
}

void write_legacy_gsol_v1(const fs::path& file) {
  // Valid GSSOL\0 magic + version 1 (gs.sol/1, refused as "made by an older version" since MC0b).
  std::ofstream out(file, std::ios::binary);
  const char magic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
  const uint32_t ver = 1;
  const uint64_t hdr_len = 2;
  out.write(magic, 6);
  out.write(reinterpret_cast<const char*>(&ver), 4);
  out.write(reinterpret_cast<const char*>(&hdr_len), 8);
  out.write("{}", 2);
}

void write_legacy_spot_v1(const fs::path& file) {
  write_file_atomic(file, R"({"schema":"gs.spotdoc/1","name":"OldSpot","spot":{"schema":"gs.spot/1"}})");
}

}  // namespace

TEST(app_u5_save_full_reopen_continue_real_engine) {
  test::TempDir tmp("u5_full_real");
  ManualPoster ui;
  AppPaths paths = AppPaths::under(tmp / "cfg");
  AppModel app(paths, ui.poster(), "hu_postflop");
  app.load();
  Settings s = app.settings().current();
  s.files.library_root = (tmp / "lib").string();
  app.update_settings(s);

  Workspace* w = app.new_window(small_river_spot());
  CHECK(w->perform("tree.build").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(w->perform("solver.go").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kFinished; }));
  CHECK_EQ(w->job().progress().iteration, 8u);

  // Save Full through Workspace::perform_save_solution(SaveMode::kFull).
  const fs::path full_file = tmp / "lib" / "Solutions" / "river_full.isol";
  const Outcome ask = w->perform_save_solution(api::SaveMode::kFull);
  CHECK(ask.kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(full_file).ok());
  CHECK(wait_workspace(*w, ui, [&] { return !w->saving_solution() && w->job().solution_saved(); }));
  CHECK(fs::exists(full_file));
  CHECK(w->job().last_save_mode() == api::SaveMode::kFull);
  const std::string saved_id = w->solution_id();
  CHECK(!saved_id.empty());

  // Reopen in browse mode: browse-only open, resumable == true, Save Solution As works (E7c).
  Workspace* b = app.open(full_file);
  CHECK(b != nullptr && b->browse_mode());
  CHECK(wait_workspace(*b, ui, [&] { return b->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(b->can_continue_solution());
  CHECK(b->solution_id() == saved_id);
  CHECK(browse_banner(b->loader()).find("Full, resumable") != std::string::npos);

  const SaveSolutionSheet browse_sheet = save_solution_sheet(*b, tmp / "lib/Solutions");
  CHECK(browse_sheet.can_save);
  CHECK_EQ(browse_sheet.modes.size(), size_t(2));
  CHECK(browse_sheet.modes[0].available && browse_sheet.modes[1].available);

  // Save As (Standard) of the opened Full solution via Solution::save.
  const fs::path copy_std = tmp / "lib" / "Solutions" / "river_copy_std.isol";
  CHECK(b->perform_save_solution(api::SaveMode::kStandard).kind == Outcome::Kind::kNeedsPath);
  CHECK(b->save_to(copy_std).ok());
  CHECK(wait_workspace(*b, ui, [&] { return !b->loader().saving() && fs::exists(copy_std); }));
  CHECK(api::probe_solution(copy_std.string()).save_mode == "standard");

  // Continue Solving from the opened Full file: frees browse-only arena, builds from file to Ready @ it 8,
  // then raises max_iterations and runs Go to iteration 14.
  CHECK(b->continue_solution().ok());
  CHECK(!b->browse_mode());
  CHECK(wait_workspace(*b, ui, [&] { return b->job().state() == api::JobState::kReady; }));
  CHECK_EQ(b->job().progress().iteration, 8u);
  CHECK(b->job().status_line().find("it 8") != std::string::npos);
  b->document().update("Raise Cap", [](SpotDocument& d) {
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 14;
    d.targets = t;
  });
  // Changing targets (not spot) does not invalidate the tree.
  CHECK(!b->job().stale());
  CHECK(b->perform("solver.go").ok());
  CHECK(wait_workspace(*b, ui, [&] { return b->job().state() == api::JobState::kFinished; }));
  CHECK_EQ(b->job().progress().iteration, 14u);
}

TEST(app_u5_deep_links_and_favorites_survive_moved_library) {
  // Base64url and ViewState link codec round trips.
  CHECK(base64url_decode(base64url_encode("{\"a\":1,\"b\":\"hi\"}")).value_or("") == "{\"a\":1,\"b\":\"hi\"}");
  ViewState vs;
  vs.tab = Tab::kBrowser;
  vs.mode = ViewMode::kEv;
  vs.grid = {GridSelection::Kind::kSeat, 1};
  vs.units = Units::kPotPercent;
  vs.filter.typed = "top_pair";
  const std::string encoded = encode_link_view(vs);
  CHECK(encoded.find("t=browser") != std::string::npos);
  CHECK(encoded.find("m=ev") != std::string::npos);
  CHECK(encoded.find("g=1") != std::string::npos);
  CHECK(encoded.find("u=pot") != std::string::npos);
  const ViewState decoded = decode_link_view(encoded);
  CHECK(decoded.mode == ViewMode::kEv && decoded.grid == vs.grid && decoded.units == Units::kPotPercent &&
        decoded.filter.typed == "top_pair");

  // isolver://open parse + format.
  const std::string open_url = format_open_link("01900000-0000-7000-8000-000000000001", "My Spot.isol", "X/B18", vs);
  CHECK(is_deep_link(open_url));
  api::Status st;
  const auto parsed = parse_deep_link(open_url, &st);
  CHECK(parsed.has_value() && st.ok());
  CHECK(parsed->kind == DeepLink::Kind::kOpen);
  CHECK(parsed->solution_id == "01900000-0000-7000-8000-000000000001");
  CHECK(parsed->file_hint == "My Spot.isol");
  CHECK(parsed->path == "X/B18");
  CHECK(parsed->view.has_value() && parsed->view->mode == ViewMode::kEv);

  // isolver://solve parse + format.
  const SpotDocument sd = small_river_spot();
  const std::string solve_url = format_solve_link(sd.spot_json);
  const auto sp = parse_deep_link(solve_url, &st);
  CHECK(sp.has_value() && st.ok() && sp->kind == DeepLink::Kind::kSolve);
  CHECK(!sp->spot_json.empty());

  // Malformed links fail cleanly.
  CHECK(!parse_deep_link("https://example.com", &st).has_value());
  CHECK(!parse_deep_link("isolver://open?path=-", &st).has_value());
  CHECK(!parse_deep_link("isolver://solve?spec=!!!", &st).has_value());

  // End-to-end resolution surviving moving the Library folder (D36 acceptance criterion!).
  test::TempDir tmp("u5_links_move");
  ManualPoster ui;
  AppPaths paths = AppPaths::under(tmp / "cfg");
  AppModel app(paths, ui.poster(), "hu_postflop_stub");
  app.load();
  const fs::path lib1 = tmp / "lib_old";
  const fs::path lib2 = tmp / "lib_moved";
  Settings s = app.settings().current();
  s.files.library_root = lib1.string();
  app.update_settings(s);

  Workspace* w = app.new_window(small_river_spot());
  CHECK(w->perform("tree.build").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(w->perform("solver.go").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kFinished; }));
  const fs::path orig_file = lib1 / "Solutions" / "fav_test.isol";
  CHECK(w->perform_save_solution(api::SaveMode::kStandard).kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(orig_file).ok());
  CHECK(wait_workspace(*w, ui, [&] { return !w->saving_solution() && w->job().solution_saved(); }));

  // Navigate to X and add favorite + capture link.
  CHECK(wait_workspace(*w, ui, [&] { return w->browser().snapshot() != nullptr; }));
  w->browser().go_to("X");
  CHECK(wait_workspace(*w, ui, [&] { return w->browser().path() == "X" && !w->browser().loading(); }));
  CHECK(app.add_favorite(*w));
  CHECK(app.add_spot_favorite(*w));
  CHECK_EQ(app.favorites().items().size(), size_t(2));
  const Favorite fav = app.favorites().items()[0];
  const std::string link = format_open_link(fav.solution_id, orig_file.string(), fav.path);

  // Close the window, MOVE the entire Library folder to lib2 (breaking the original file hint path!).
  app.close_window(w);
  CHECK(app.windows().empty());
  fs::rename(lib1, lib2);
  s.files.library_root = lib2.string();
  app.update_settings(s);
  CHECK(!fs::exists(orig_file));
  CHECK(fs::exists(lib2 / "Solutions" / "fav_test.isol"));
  CHECK_EQ(app.favorites().items().size(), size_t(2));  // favorites.json moved with library

  // DeepLinkRouter resolves BOTH the favorite (with stale hint) and the isolver:// link via SolutionID!
  DeepLinkRouter router(app);
  const RouteResult rr = router.route_favorite(app.favorites().items()[0]);
  CHECK(rr.status.ok());
  CHECK(rr.workspace != nullptr && rr.opened_new_window);
  CHECK(rr.resolved_file.filename() == "fav_test.isol");
  CHECK(wait_workspace(*rr.workspace, ui,
                       [&] { return rr.workspace->loader().phase() == SolutionLoader::Phase::kOpen &&
                                    rr.workspace->browser().snapshot() != nullptr; }));
  CHECK(rr.workspace->browser().path() == "X");

  // Routing the link again focuses the existing window rather than opening a duplicate.
  const RouteResult rr2 = router.route_url(link);
  CHECK(rr2.status.ok() && rr2.workspace == rr.workspace && !rr2.opened_new_window);

  // Routing isolver://solve opens a new Spot window on Tab::kTree.
  const RouteResult rs = router.route_url(solve_url);
  CHECK(rs.status.ok() && rs.workspace != nullptr && rs.opened_new_window);
  CHECK(rs.workspace->tab() == Tab::kTree);

  // Rename and remove favorite.
  CHECK(app.rename_favorite(0, "My Renamed Favorite"));
  CHECK(app.favorites().items()[0].title == "My Renamed Favorite");
  CHECK(app.remove_favorite(1));
  CHECK_EQ(app.favorites().items().size(), size_t(1));
}

TEST(app_u5_library_model_store_and_legacy_files) {
  test::TempDir tmp("u5_library_model");
  const fs::path lib_root = tmp / "lib";
  ensure_library(lib_root);

  // Create two real solutions (Standard + Full), an unsolved .ispot, and two legacy v1 files.
  ManualPoster ui;
  AppPaths paths = AppPaths::under(tmp / "cfg");
  AppModel app(paths, ui.poster(), "hu_postflop");
  app.load();
  Settings s = app.settings().current();
  s.files.library_root = lib_root.string();
  app.update_settings(s);

  Workspace* w = app.new_window(small_river_spot());
  CHECK(w->perform("tree.build").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(w->perform("solver.go").ok());
  CHECK(wait_workspace(*w, ui, [&] { return w->job().state() == api::JobState::kFinished; }));

  const fs::path std_file = lib_root / "Solutions" / "SRP" / "river_std.isol";
  fs::create_directories(std_file.parent_path());
  CHECK(w->perform_save_solution(api::SaveMode::kStandard).kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(std_file).ok());
  CHECK(wait_workspace(*w, ui, [&] { return !w->saving_solution(); }));

  const fs::path full_file = lib_root / "Solutions" / "river_full.isol";
  CHECK(w->perform_save_solution(api::SaveMode::kFull).kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(full_file).ok());
  CHECK(wait_workspace(*w, ui, [&] { return !w->saving_solution(); }));
  const std::string full_id = w->solution_id();

  // An unsolved spot under Trees/ (different board so its spot_key isn't solved).
  SpotDocument unsolved = default_spot_document();
  unsolved.name = "UnsolvedFlop";
  CHECK(save_spot_document(unsolved, lib_root / "Trees" / "UnsolvedFlop.ispot").ok());

  // Legacy gs.sol/1 and gs.spotdoc/1 files (MC0b open question -> listed as "Made by an older version").
  write_legacy_gsol_v1(lib_root / "Solutions" / "old_v1_solve.isol");
  write_legacy_spot_v1(lib_root / "Trees" / "old_v1_spot.ispot");

  LibraryModel lib(ui.poster());
  lib.set_root(lib_root);
  CHECK(wait_library(lib, ui, [&] { return !lib.scanning() && !lib.loading(); }));

  CHECK_EQ(lib.total_solutions(), 2);
  CHECK_EQ(lib.full_solutions_count(), 1);
  CHECK_EQ(lib.legacy_count(), 2);
  CHECK_EQ(lib.unsolved_spots().size(), size_t(1));
  CHECK(lib.unsolved_spots()[0].title == "UnsolvedFlop");

  // In All view: both valid solutions AND both old-version files are listed!
  int sol_rows = 0, legacy_rows = 0;
  for (const auto& row : lib.rows()) {
    if (row.kind == LibraryRow::Kind::kSolution) ++sol_rows;
    if (row.kind == LibraryRow::Kind::kIssue && row.legacy) {
      ++legacy_rows;
      CHECK(row.badge == "Made by an older version");
    }
  }
  CHECK_EQ(sol_rows, 2);
  CHECK_EQ(legacy_rows, 2);

  // Grouping by spot groups the two solutions sharing the same spot_key.
  lib.set_group_by_spot(true);
  int headers = 0;
  for (const auto& row : lib.rows())
    if (row.kind == LibraryRow::Kind::kGroupHeader) ++headers;
  CHECK_EQ(headers, 1);

  // Tags: set tags on full_id, verify tags list and tag filtering.
  lib.set_tags(full_id, {"srp", "river"});
  CHECK(wait_library(lib, ui, [&] { return !lib.tags().empty() && !lib.loading(); }));
  CHECK_EQ(lib.tags().size(), size_t(2));
  lib.set_section(LibrarySection::kTag, "srp");
  CHECK(wait_library(lib, ui, [&] { return !lib.loading(); }));
  CHECK_EQ(lib.records().size(), size_t(1));
  CHECK(lib.records()[0].solution_id == full_id);

  // Search grammar (mode:full) & invalid search error.
  lib.set_section(LibrarySection::kAll);
  lib.set_search("mode:full");
  CHECK(wait_library(lib, ui, [&] { return !lib.loading(); }));
  CHECK_EQ(lib.records().size(), size_t(1));
  lib.set_search("boguskey:123");
  CHECK(wait_library(lib, ui, [&] { return !lib.loading(); }));
  CHECK(!lib.search_error().empty());
  lib.set_search("");
  CHECK(wait_library(lib, ui, [&] { return !lib.loading() && lib.search_error().empty(); }));

  // Load detail: spot, provenance, seats.
  lib.load_detail(full_id);
  CHECK(wait_library(lib, ui, [&] { return lib.detail().has_value(); }));
  CHECK(!lib.detail()->spot_json.empty());
  CHECK(!lib.detail()->provenance_json.empty());
  CHECK_EQ(lib.detail()->record.seats.size(), size_t(2));

  // Older version section lists the two legacy files.
  lib.set_section(LibrarySection::kOlderVersion);
  CHECK_EQ(lib.rows().size(), size_t(2));
  for (const auto& r : lib.rows()) CHECK(r.badge == "Made by an older version");

  // Unsolved spots section lists UnsolvedFlop.
  lib.set_section(LibrarySection::kUnsolvedSpots);
  CHECK_EQ(lib.rows().size(), size_t(1));
  CHECK(lib.rows()[0].title == "UnsolvedFlop");

  // Second rescan STILL finds the unchanged legacy files (not hidden by Store's scan_errors cache!).
  lib.rescan();
  CHECK(wait_library(lib, ui, [&] { return !lib.scanning() && !lib.loading(); }));
  CHECK_EQ(lib.legacy_count(), 2);

  // Remove with delete_file deletes the file on disk and drops it from the index.
  lib.set_section(LibrarySection::kAll);
  lib.remove_solution(full_id, true);
  CHECK(wait_library(lib, ui, [&] { return !lib.loading() && lib.total_solutions() == 1; }));
  CHECK(!fs::exists(full_file));
}

TEST(app_u5_solver_registry_parking) {
  test::TempDir tmp("u5_parking");
  ManualPoster ui;
  AppPaths paths = AppPaths::under(tmp / "cfg");
  AppModel app(paths, ui.poster(), "hu_postflop");
  app.load();
  Settings s = app.settings().current();
  s.files.library_root = (tmp / "lib").string();
  app.update_settings(s);

  // Build and solve window 1 (real small river spot -> non-zero arena_bytes).
  Workspace* w1 = app.new_window(small_river_spot());
  CHECK(w1->perform("tree.build").ok());
  CHECK(wait_workspace(*w1, ui, [&] { return w1->job().state() == api::JobState::kReady; }));
  CHECK(w1->perform("solver.go").ok());
  CHECK(wait_workspace(*w1, ui, [&] { return w1->job().state() == api::JobState::kFinished; }));
  CHECK(w1->arena_bytes() > 0);
  CHECK(w1->can_park());

  // Build and solve window 2.
  Workspace* w2 = app.new_window(small_river_spot());
  app.registry().note_activated(w2);
  CHECK(w2->perform("tree.build").ok());
  CHECK(wait_workspace(*w2, ui, [&] { return w2->job().state() == api::JobState::kReady; }));
  CHECK(w2->perform("solver.go").ok());
  CHECK(wait_workspace(*w2, ui, [&] { return w2->job().state() == api::JobState::kFinished; }));
  CHECK(w2->arena_bytes() > 0);

  // Lower budget to 1.5x one arena: activating w2 parks the oldest unfocused window (w1)!
  const uint64_t one = w2->arena_bytes();
  app.registry().set_budget_bytes(one + one / 2);
  std::vector<Workspace*> parked;
  CHECK(app.registry().activate(w2, &parked).ok());
  CHECK_EQ(parked.size(), size_t(1));
  CHECK(parked[0] == w1);
  CHECK(w1->parked());
  CHECK_EQ(w1->arena_bytes(), uint64_t(0));
  CHECK(!w2->parked());

  // Focusing w1 again automatically unparks w1 (reloads from cache) and parks w2!
  parked.clear();
  CHECK(app.registry().activate(w1, &parked).ok());
  CHECK(!w1->parked());
  CHECK(w2->parked());
  CHECK(wait_workspace(*w1, ui,
                       [&] { return w1->loader().phase() == SolutionLoader::Phase::kOpen &&
                                    w1->browser().snapshot() != nullptr; }));
  CHECK(w1->browser().source() != nullptr);
}
