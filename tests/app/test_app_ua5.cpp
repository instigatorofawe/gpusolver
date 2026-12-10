// UA5 (docs/design/unified_app.md §3.8, docs/design/ua5.md): custom rake structures, in the app core.
// * Structures: validation (as RakeRule::validate and the spot check), the line in words, the cap a player count
//   gets, game.rake in a spot's chips and back, the heads-up fill.
// * The rake library: the built-ins, the user's structures saved by name (add, replace, refuse built-in and duplicate
//   names, delete), the JSON file written and read back, a broken file.
// * The rake editor sheet's model: the fields, the tier table and its messages, the live line, Save and Delete.
// * The preflop tab's Rake choice: the presets, the library's structures, the file's rake, Custom...; a structure and
//   the editor's Use write game.rake (tiers included) as one undo step that check_spot accepts.
// * The heads-up tree tab's "from structure" picker: a structure and the players dealt in fill Rake % and Rake cap.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>

#include "app/app_model.hpp"
#include "app/file_io.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/rake_editor.hpp"
#include "app/rake_library.hpp"
#include "app/settings.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

json spot_of(const std::string& text) {
  json j = json::parse(text);
  return j.contains("spot") ? j["spot"] : j;
}

RakeStructure tiered(RakeTierBasis by = RakeTierBasis::kDealt) {
  RakeStructure s;
  s.name = "Club 6-max";
  s.pct = 4;  // (5% with these caps is the built-in example by players dealt in)
  s.cap_bb = 1;
  s.by = by;
  s.tiers = {{3, 2}, {5, 3}};
  return s;
}

std::string check_error(const std::string& spot) {
  const api::SpotCheck c = api::check_spot(spot);
  return c.status.ok() ? std::string() : c.status.location + ": " + c.status.message;
}

}  // namespace

TEST(app_ua5_structures) {
  RakeStructure s = tiered();
  CHECK(validate_rake(s).empty());
  CHECK(rake_summary(s) == "4%, cap 1 bb heads-up, 2 bb for 3-4 players, 3 bb for 5+ (players dealt in), no flop no drop");
  CHECK(rake_cap_for(s, 2) == 1.0 && rake_cap_for(s, 4) == 2.0 && rake_cap_for(s, 9) == 3.0);
  s.by = RakeTierBasis::kSawFlop;
  s.no_flop_no_drop = false;
  CHECK(rake_summary(s) == "4%, cap 1 bb heads-up, 2 bb for 3-4 players, 3 bb for 5+ (players who saw the flop), "
                           "preflop pots raked too (cap 1 bb)");
  s.cap_bb = std::nullopt;  // pots that end preflop: no tier applies, no cap
  CHECK(rake_summary(s).ends_with("preflop pots raked too (no cap)"));
  s.by = RakeTierBasis::kDealt;  // by players dealt in: the table's tier, as for any pot
  CHECK(rake_summary(s).ends_with("(players dealt in), preflop pots raked too"));
  RakeStructure flat;
  flat.pct = 4.5;
  CHECK(rake_summary(flat) == "4.5%, no cap, no flop no drop");
  flat.cap_bb = 0.6;
  CHECK(rake_summary(flat) == "4.5%, cap 0.6 bb, no flop no drop");
  CHECK(rake_summary(RakeStructure{}) == "No rake");
  RakeStructure one = tiered();
  one.tiers = {{2, 1.5}, {10, 4}};
  CHECK(rake_summary(one) == "4%, cap 1.5 bb for 2-9 players, 4 bb for 10 players (players dealt in), no flop no drop");
  one.tiers = {{2, 1.5}};
  CHECK(rake_summary(one) == "4%, cap 1.5 bb for any number of players (players dealt in), no flop no drop");
  // Validation as the core and the spot check.
  RakeStructure bad = tiered();
  bad.pct = 101;
  CHECK(!validate_rake(bad).empty());
  bad = tiered();
  bad.cap_bb = -1;
  CHECK(!validate_rake(bad).empty());
  bad = tiered();
  bad.tiers = {{3, 2}, {3, 3}};
  CHECK(validate_rake(bad).find("tier 2") != std::string::npos);
  bad.tiers = {{1, 2}};
  CHECK(!validate_rake(bad).empty());
  bad.tiers = {{11, 2}};
  CHECK(!validate_rake(bad).empty());
  bad.tiers.assign(11, RakeTierRow{2, 1});
  CHECK(validate_rake(bad).find("at most 10") != std::string::npos);
  // game.rake in chips (100 per bb) and back.
  const json r = json::parse(rake_json(tiered(), 100));
  CHECK(r == json::parse(R"({"pct":4,"cap":100,"cap_tiers":{"by":"dealt","tiers":[{"players_gte":3,"cap":200},)"
                         R"({"players_gte":5,"cap":300}]}})"));
  RakeStructure sf = tiered(RakeTierBasis::kSawFlop);
  sf.no_flop_no_drop = false;
  sf.cap_bb = std::nullopt;
  const json r2 = json::parse(rake_json(sf, 100));
  CHECK(r2["no_flop_no_drop"] == false && !r2.contains("cap") && r2["cap_tiers"]["by"] == "saw_flop");
  CHECK(json::parse(rake_json(flat, 100))["cap"] == 60);  // 0.6 bb: 60 chips, not 60.000000000000007
  const auto back = rake_from_json(rake_json(tiered(), 100), 100);
  CHECK(back && same_rake(*back, tiered()) && back->name.empty());
  CHECK(!rake_from_json("[]", 100) && !rake_from_json(R"({"pct":"5"})", 100) &&
        !rake_from_json(R"({"pct":5,"cap_tiers":{"by":"x","tiers":[]}})", 100) && !rake_from_json("{}", 0));
  CHECK(same_rake(*rake_from_json(R"({"pct":0})", 100), RakeStructure{}));
  // Every built-in structure makes a spot rake check_spot accepts (a 6-max preflop spot).
  CHECK(builtin_rake_structures().size() == 5 && builtin_rake_structures()[1].name == "5%, cap 4bb (50NL)");
  for (const RakeStructure& b : builtin_rake_structures()) {
    CHECK(b.builtin && validate_rake(b).empty());
    json sp = spot_of(preflop_spot_json(PreflopSetup{}));
    sp["game"]["rake"] = json::parse(rake_json(b, 100));
    CHECK(check_error(sp.dump()).empty());
  }
  // The heads-up fill: the cap for the players dealt in; tiers by players at the flop count two.
  FlatRake f = heads_up_rake(tiered(), 6, 10);
  CHECK(f.pct == 4 && f.cap_chips && *f.cap_chips == 30);
  CHECK(*heads_up_rake(tiered(), 2, 10).cap_chips == 10 && *heads_up_rake(tiered(), 3, 10).cap_chips == 20);
  CHECK(*heads_up_rake(tiered(RakeTierBasis::kSawFlop), 6, 10).cap_chips == 10);
  CHECK(!heads_up_rake(RakeStructure{}, 6, 10).cap_chips);
  const json hu = json::parse(read_file(test::source_path("schemas/examples/S3_QsJh2h.ispot")).value_or("{}"));
  json withtiers = hu;
  withtiers["spot"]["game"]["rake"] = {{"pct", 3}, {"no_flop_no_drop", true}, {"cap_tiers", {{"by", "saw_flop"}}}};
  const auto filled = with_flat_rake(withtiers.dump(), f);
  CHECK(filled.has_value());
  const json fr = spot_of(*filled)["game"]["rake"];
  CHECK(fr == json::parse(R"({"pct":4,"cap":30,"no_flop_no_drop":true})"));
  CHECK(check_error(*filled).empty());
  CHECK(!with_flat_rake("[]", f));
  const auto rs = spot_rake(*filled);
  CHECK(rs && rs->pct == 4 && rs->cap_bb == 3.0);
  CHECK(spot_rake(R"({"schema":"gs.spot/2","game":{"bb":10}})")->pct == 0);
  CHECK(!spot_rake("not json"));
}

TEST(app_ua5_library) {
  test::TempDir tmp("ua5lib");
  const fs::path file = tmp / "cfg" / "rake_structures.json";
  RakeLibrary lib(file);
  CHECK(lib.load());  // no file: no user structures
  CHECK(lib.user().empty() && lib.all().size() == builtin_rake_structures().size());
  CHECK(lib.find("none (RAKE-FREE)") && lib.find("none (RAKE-FREE)")->builtin);
  // Add, then refusals: no name, a built-in's name, an invalid rake.
  const uint64_t r0 = lib.revision();
  CHECK(lib.put(tiered()).empty() && lib.revision() > r0);
  RakeStructure noname = tiered();
  noname.name = "   ";
  CHECK(!lib.put(noname).empty());
  RakeStructure clash = tiered();
  clash.name = "5%, cap 4bb (50nl)";
  CHECK(lib.put(clash).find("built-in") != std::string::npos);
  RakeStructure bad = tiered();
  bad.name = "Bad";
  bad.tiers = {{4, 1}, {3, 1}};
  CHECK(!lib.put(bad).empty() && !lib.find("Bad"));
  // Replace by name (trimmed, any case), rename over another refused.
  RakeStructure again = tiered();
  again.name = "  club 6-MAX ";
  again.pct = 3;
  CHECK(lib.put(again).empty() && lib.user().size() == 1 && lib.user()[0].pct == 3 && lib.user()[0].name == "club 6-MAX");
  RakeStructure other = tiered(RakeTierBasis::kSawFlop);
  other.name = "Zone";
  CHECK(lib.put(other).empty() && lib.user().size() == 2);
  RakeStructure rename = other;
  rename.name = "club 6-max";
  CHECK(lib.put(rename, "Zone").find("another structure") != std::string::npos);
  rename.name = "Zone fast";
  CHECK(lib.put(rename, "Zone").empty() && lib.user().size() == 2 && lib.user()[1].name == "Zone fast");
  // match(): built-ins first, then the user's.
  RakeStructure low;
  low.pct = 5;
  low.cap_bb = 4;
  CHECK(lib.match(low) && lib.match(low)->name == "5%, cap 4bb (50NL)");
  CHECK(lib.match(other) && lib.match(other)->name == "Zone fast");
  // Saved and read back by a new library (the file under the config directory).
  std::string err;
  CHECK(lib.save(&err));
  CHECK(fs::exists(file));
  RakeLibrary lib2(file);
  CHECK(lib2.load(&err) && err.empty());
  CHECK(lib2.user() == lib.user());
  CHECK(json::parse(read_file(file).value_or("{}"))["schema"] == "isolver.rake/1");
  // Delete: user structures only.
  CHECK(!lib2.remove("None (rake-free)") && lib2.remove("ZONE FAST") && lib2.user().size() == 1);
  // A broken entry is skipped (counted), a broken file is refused with a reason.
  json j = json::parse(lib.to_json());
  j["structures"].push_back({{"name", "Broken"}, {"pct", "five"}});
  j["structures"].push_back(json::parse(R"({"name":"Unordered","pct":5,"cap_bb":1,"tiers":{"by":"dealt","rows":[)"
                                        R"({"players_gte":4,"cap_bb":1},{"players_gte":3,"cap_bb":2}]}})"));
  j["structures"].push_back({{"name", "None (rake-free)"}, {"pct", 1}});  // a built-in's name
  { std::ofstream(file) << j.dump(); }
  err.clear();
  RakeLibrary lib3(file);
  CHECK(lib3.load(&err) && lib3.user().size() == 2 && err.find("3 rake structure") != std::string::npos);
  { std::ofstream(file) << "[1, 2]"; }
  err.clear();
  RakeLibrary lib4(file);
  CHECK(!lib4.load(&err) && lib4.user().empty() && !err.empty());
  // In memory only: save does nothing and succeeds.
  RakeLibrary mem;
  CHECK(mem.put(tiered()).empty() && mem.save());
}

// The library never loses the user's structures: a file that does not read is moved aside (never written over) by the
// next save, and the user is told; entries that do not read, or are named as a built-in, are written back by a save.
TEST(app_ua5_library_keeps_user_structures) {
  test::TempDir tmp("ua5keep");
  const fs::path file = tmp / "rake_structures.json";
  const fs::path bak = tmp / "rake_structures.unreadable.json";
  RakeLibrary good(file);
  CHECK(good.load());
  for (const char* n : {"A", "B", "C", "D", "E"}) {
    RakeStructure s = tiered();
    s.name = n;
    CHECK(good.put(s).empty());
  }
  CHECK(good.save());
  // A hand edit leaves a trailing comma: not a library. The load says so and that the file is kept.
  std::string text = read_file(file).value_or("");
  text.insert(text.rfind(']'), ",");
  { std::ofstream(file) << text; }
  RakeLibrary lib(file);
  std::string err;
  CHECK(!lib.load(&err) && lib.user().empty() && lib.unreadable());
  CHECK(err.find("not an isolver.rake/1 file") != std::string::npos);
  CHECK(err.find("rake_structures.json is kept as it is") != std::string::npos &&
        err.find("rake_structures.unreadable.json") != std::string::npos);
  CHECK(read_file(file).value_or("") == text);  // loading changes nothing
  // The editor says so before Save; Save moves the file aside, then writes the new library, and says where it went.
  RakeEditorModel ed(lib);
  RakeStructure z = tiered();
  z.name = "Z";
  ed.open(z, RakeEditorModel::Purpose::kLibrary);
  CHECK(ed.save_note().find("the unreadable rake_structures.json is kept as rake_structures.unreadable.json") !=
        std::string::npos);
  std::string note;
  err.clear();
  CHECK(ed.save(&err, &note) && err.empty());
  CHECK(note == "the unreadable rake_structures.json was kept as rake_structures.unreadable.json");
  CHECK(!lib.unreadable() && read_file(bak).value_or("") == text);  // every old structure is still on disk
  RakeLibrary back(file);
  CHECK(back.load() && back.user().size() == 1 && back.user()[0].name == "Z");
  // The next save writes over the new file only (no second backup).
  note.clear();
  CHECK(lib.remove("Z") && lib.save(&err, &note) && note.empty() && !fs::exists(tmp / "rake_structures.unreadable-2.json"));
  // A second unreadable file gets the next free backup name.
  { std::ofstream(file) << "{\"schema\": \"isolver.rake/1\", \"structures\": [}"; }
  RakeLibrary lib2(file);
  CHECK(!lib2.load(&err) && lib2.backup_path() == tmp / "rake_structures.unreadable-2.json");
  CHECK(lib2.put(z).empty() && lib2.save(&err, &note) && fs::exists(tmp / "rake_structures.unreadable-2.json"));
  CHECK(read_file(bak).value_or("") == text);  // the first backup untouched
  // Entries the load cannot list (unreadable, invalid, a duplicate, a built-in's name) are written back by a save, after
  // the user's structures, as they were.
  json j = json::parse(good.to_json());
  j["structures"].push_back({{"name", "Broken"}, {"pct", "five"}});
  j["structures"].push_back({{"name", "a"}, {"pct", 3}});                 // "A" again, any case
  j["structures"].push_back({{"name", "None (rake-free)"}, {"pct", 1}});  // a built-in's name
  { std::ofstream(file) << j.dump(); }
  RakeLibrary lib3(file);
  err.clear();
  CHECK(lib3.load(&err) && lib3.user().size() == 5 && lib3.kept_entries() == 3);
  CHECK(err.find("3 rake structure(s)") != std::string::npos && err.find("kept in the file") != std::string::npos);
  CHECK(lib3.remove("B") && lib3.put(z).empty() && lib3.save(&err));
  const json saved = json::parse(read_file(file).value_or("{}"));
  CHECK(saved["structures"].size() == 8);  // A C D E Z, then the three kept
  for (size_t k = 5; k < 8; ++k) CHECK(saved["structures"][k] == j["structures"][k]);
  RakeLibrary lib4(file);
  CHECK(lib4.load() && lib4.user().size() == 5 && lib4.kept_entries() == 3 && lib4.find("Z"));
}

TEST(app_ua5_editor_model) {
  test::TempDir tmp("ua5ed");
  RakeLibrary lib(tmp / "rake_structures.json");
  CHECK(lib.load());
  RakeEditorModel ed(lib);
  CHECK(!ed.is_open());
  // Opened on a document's rake that is a built-in: that entry selected, its name filled.
  RakeStructure low;
  low.pct = 5;
  low.cap_bb = 4;
  ed.open(low, RakeEditorModel::Purpose::kPreflop);
  CHECK(ed.is_open() && ed.purpose() == RakeEditorModel::Purpose::kPreflop);
  CHECK(ed.selected() == 1 && ed.text(RakeEditorModel::kName) == "5%, cap 4bb (50NL)");
  CHECK(ed.text(RakeEditorModel::kPct) == "5" && ed.text(RakeEditorModel::kCap) == "4");
  CHECK(ed.can_use() && !ed.can_save() && !ed.can_delete());
  CHECK(ed.save_note().find("built in") != std::string::npos);
  CHECK(ed.summary() == "5%, cap 4 bb, no flop no drop");
  // Edit into a tiered structure: the selection follows (none), messages per field and row.
  ed.set_text(RakeEditorModel::kName, "Club 6-max");
  ed.set_text(RakeEditorModel::kPct, "4");
  ed.set_text(RakeEditorModel::kCap, "1 bb");
  CHECK(ed.selected() == -1 && ed.message(RakeEditorModel::kCap).empty());
  CHECK(ed.add_tier());
  CHECK(ed.tiers().size() == 1 && ed.tiers()[0].players == "3" && ed.tiers()[0].cap == "1 bb");
  ed.set_tier_cap(0, "2");
  CHECK(ed.add_tier() && ed.tiers()[1].players == "4" && ed.tiers()[1].cap == "2");
  ed.set_tier_players(1, "5");
  ed.set_tier_cap(1, "3");
  CHECK(ed.error().empty());
  CHECK(ed.summary() == "4%, cap 1 bb heads-up, 2 bb for 3-4 players, 3 bb for 5+ (players dealt in), no flop no drop");
  const std::optional<RakeStructure> d = ed.draft();
  CHECK(d && same_rake(*d, tiered()) && d->name == "Club 6-max");
  // Invalid input: the field's message, the first problem in the line, no draft, no Use.
  ed.set_text(RakeEditorModel::kPct, "five");
  CHECK(!ed.message(RakeEditorModel::kPct).empty() && !ed.draft() && !ed.can_use() && !ed.can_save());
  CHECK(ed.summary().starts_with("Rake: "));
  ed.set_text(RakeEditorModel::kPct, "4%");
  ed.set_tier_players(1, "3");
  CHECK(ed.tiers()[1].message.find("row above") != std::string::npos && ed.error().starts_with("Tier 2"));
  ed.set_tier_players(1, "11");
  CHECK(!ed.tiers()[1].message.empty());
  ed.set_tier_players(1, "5");
  ed.set_tier_cap(1, "-1");
  CHECK(!ed.tiers()[1].message.empty());
  ed.set_tier_cap(1, "3");
  ed.set_text(RakeEditorModel::kCap, "-2");
  CHECK(!ed.message(RakeEditorModel::kCap).empty());
  ed.set_text(RakeEditorModel::kCap, "1");
  // By players who saw the flop; no flop no drop off.
  ed.set_tier_by(1);
  ed.set_no_flop_no_drop(false);
  CHECK(ed.tier_by() == 1 && !ed.no_flop_no_drop() && ed.draft()->by == RakeTierBasis::kSawFlop);
  ed.set_tier_by(0);
  ed.set_no_flop_no_drop(true);
  // Save: adds, writes the file; the entry is selected; Save again replaces; Delete removes it.
  CHECK(ed.can_save() && ed.save_note().find("adds") != std::string::npos);
  std::string err;
  CHECK(ed.save(&err));
  CHECK(lib.user().size() == 1 && ed.selected() == int(builtin_rake_structures().size()) && ed.can_delete());
  CHECK(ed.save_note().find("is in the library") != std::string::npos);
  RakeLibrary disk(tmp / "rake_structures.json");
  CHECK(disk.load() && disk.user().size() == 1 && disk.user()[0].name == "Club 6-max");
  ed.set_text(RakeEditorModel::kPct, "4.5");
  CHECK(ed.save_note().find("replaces") != std::string::npos && ed.save() && lib.user()[0].pct == 4.5);
  CHECK(ed.entries().size() == builtin_rake_structures().size() + 1);
  // Selecting a built-in loads it; a built-in cannot be deleted.
  ed.select(3);
  CHECK(ed.text(RakeEditorModel::kName) == "Example: cap by players dealt in" && ed.tiers().size() == 2 &&
        !ed.can_delete());
  CHECK(!ed.remove_selected(&err));
  ed.select(int(builtin_rake_structures().size()));
  CHECK(ed.can_delete() && ed.remove_selected(&err) && lib.user().empty());
  CHECK(disk.load() && disk.user().empty());
  // Tier rows: remove, and at most ten.
  ed.remove_tier(0);
  CHECK(ed.tiers().size() == 1);
  while (ed.add_tier()) {
  }
  CHECK(int(ed.tiers().size()) == kMaxRakeTierRows);
  // Library purpose: no Use.
  ed.open(RakeStructure{}, RakeEditorModel::Purpose::kLibrary);
  CHECK(!ed.can_use() && ed.selected() == 0 && ed.text(RakeEditorModel::kCap).empty());
  ed.close();
  CHECK(!ed.is_open());
}

TEST(app_ua5_preflop_rake_choice) {
  test::TempDir tmp("ua5pf");
  Harness h;
  RakeLibrary lib;
  CHECK(lib.put(tiered()).empty());
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_document(PreflopSetup{}));
  PreflopTabModel m(w);
  // Without a library: the built-ins, then Custom...
  std::vector<std::string> items = m.choice_items("pf.rake");
  CHECK(items.size() == 6 && items[0] == "None (rake-free)" && items[1] == "5%, cap 4bb (50NL)" &&
        items[3] == "Example: cap by players dealt in" && items.back() == "Custom...");
  m.set_rake_library(&lib);
  items = m.choice_items("pf.rake");
  CHECK(items.size() == 7 && items[5] == "Club 6-max" && m.rake_editor_item() == 6);
  CHECK(m.choice("pf.rake") == 0 && !m.rake_item(6) && m.rake_item(5)->name == "Club 6-max");
  // A structure: game.rake in chips with its tiers, one undo step, a spot check_spot accepts.
  m.set_choice("pf.rake", 5);
  json rk = spot_of(w.document().doc().spot_json)["game"]["rake"];
  CHECK(rk == json::parse(rake_json(tiered(), 100)));
  CHECK(w.document().undo_stack().undo_title() == "Undo Change Rake");
  CHECK(check_error(w.document().doc().spot_json).empty());
  CHECK(m.choice("pf.rake") == 5 && m.setup().rake == RakePreset::kCustom);
  CHECK(w.document().doc().name.find("rake 4%, cap 1 bb heads-up") != std::string::npos);
  CHECK(m.custom_note().find("rake") == std::string::npos);  // a library structure: nothing to explain
  CHECK(m.current_rake().name == "Club 6-max");
  // Custom... writes nothing; a preset goes back to the preset's JSON.
  m.set_choice("pf.rake", m.rake_editor_item());
  CHECK(spot_of(w.document().doc().spot_json)["game"]["rake"] == rk);
  m.set_choice("pf.rake", 2);
  CHECK(spot_of(w.document().doc().spot_json)["game"]["rake"] == json::parse(R"({"pct":5,"cap":60})"));
  // The editor's Use: a rake no structure has, then the file's item before Custom...
  RakeStructure own = tiered(RakeTierBasis::kSawFlop);
  own.name.clear();
  own.pct = 4.5;
  CHECK(m.apply_rake(own));
  CHECK(!m.apply_rake(own));  // nothing changed
  items = m.choice_items("pf.rake");
  CHECK(items.size() == 8 && items[6].starts_with("As in the spot file: 4.5%") && m.choice("pf.rake") == 6);
  CHECK(m.custom_note().find("not one of the rake structures") != std::string::npos);
  CHECK(m.current_rake().name.empty() && same_rake(m.current_rake(), own));
  CHECK(spot_of(w.document().doc().spot_json)["game"]["rake"]["cap_tiers"]["by"] == "saw_flop");
  CHECK(check_error(w.document().doc().spot_json).empty());
  // Use of a preset's rake writes the preset; of no rake, None.
  RakeStructure low;
  low.pct = 5;
  low.cap_bb = 4;
  CHECK(m.apply_rake(low) && m.choice("pf.rake") == 1 && m.setup().rake == RakePreset::kLow);
  CHECK(m.apply_rake(RakeStructure{}) && m.choice("pf.rake") == 0);
  CHECK(spot_of(w.document().doc().spot_json)["game"]["rake"] == json::parse(R"({"pct":0})"));
  // Undo walks back through them.
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(m.choice("pf.rake") == 1);
  // An invalid structure is refused.
  RakeStructure bad = own;
  bad.tiers = {{5, 1}, {4, 1}};
  CHECK(!m.apply_rake(bad));
  // A file's rake in another chip scale (200 per bb) maps to the structure in bb.
  json sp = spot_of(w.document().doc().spot_json);
  sp["game"]["bb"] = 200;
  sp["game"]["sb"] = 100;
  sp["game"]["rake"] = json::parse(rake_json(tiered(), 200));
  CHECK(w.edit_spot("Paste", sp.dump()));
  m.sync();
  CHECK(m.choice("pf.rake") == 5 && m.current_rake().name == "Club 6-max");
}

TEST(app_ua5_tree_tab_rake_picker) {
  test::TempDir tmp("ua5tree");
  ManualPoster ui;
  WorkspaceEnv e;
  e.engine_id = "hu_postflop_stub";
  e.post_to_ui = ui.poster();
  e.library_root = tmp / "lib";
  Workspace ws(e, Settings{}, default_spot_document());
  TreeTabModel m(ws, Settings{}, ui.poster());
  RakeLibrary lib;
  CHECK(lib.put(tiered()).empty());
  const std::vector<std::string> before = m.rake_structure_items();
  CHECK(before.size() == 1 + builtin_rake_structures().size() && before[0] == "Choose a structure...");
  m.set_rake_library(&lib);
  const std::vector<std::string> items = m.rake_structure_items();
  CHECK(items.size() == before.size() + 1 && items.back() == "Club 6-max");
  CHECK(m.rake_structure() == 0 && m.rake_players() == 6);
  CHECK(m.rake_structure_note().find("players dealt in") != std::string::npos);
  // Club 6-max with 6 dealt in: 4%, cap 3 bb = 30 chips (bb 10); the fields follow; one undo step.
  const int club = int(items.size()) - 1;
  CHECK(m.set_rake_structure(club));
  CHECK(m.field("rake.pct").text == "4" && m.field("rake.cap").text == "30");
  CHECK(ws.document().undo_stack().undo_title() == "Undo Rake From Structure");
  CHECK(m.rake_structure() == club && m.rake_structure_note() == "4%, cap 3 bb with 6 players dealt in");
  CHECK(check_error(ws.document().doc().spot_json).empty());
  // Heads-up dealt in: 1 bb; three: 2 bb.
  CHECK(m.set_rake_players(2) && m.field("rake.cap").text == "10");
  CHECK(m.set_rake_players(3) && m.field("rake.cap").text == "20");
  CHECK(!m.set_rake_players(3));
  // A structure by players who saw the flop: two saw it, whatever was dealt.
  RakeStructure sf = tiered(RakeTierBasis::kSawFlop);
  sf.name = "Zone";
  CHECK(lib.put(sf).empty());
  CHECK(m.set_rake_structure(int(m.rake_structure_items().size()) - 1) && m.field("rake.cap").text == "10");
  CHECK(m.rake_structure_note() == "4%, cap 1 bb (two players saw the flop)");
  // A hand edit of the cap: no structure shown any more.
  CHECK(m.edit("rake.cap", "25"));
  m.end_edit();
  CHECK(m.rake_structure() == 0);
  // None: no rake, no cap.
  CHECK(m.set_rake_structure(1) && m.field("rake.pct").text == "0" && m.field("rake.cap").text.empty());
  CHECK(m.rake_structure_note() == "No rake");
  // Out of range: nothing.
  CHECK(!m.set_rake_structure(0) && !m.set_rake_structure(99));
}

// A heads-up spot opened with cap tiers by players who saw the flop: the tree tab's Rake cap shows the cap the solve
// uses (the tier for two players), the row says where it comes from, and an edit makes the typed cap the one cap (the
// tiers go), so the field and the compiled tree never disagree.
TEST(app_ua5_tree_tab_rake_cap_follows_tiers) {
  test::TempDir tmp("ua5treecap");
  ManualPoster ui;
  WorkspaceEnv e;
  e.engine_id = "hu_postflop_stub";
  e.post_to_ui = ui.poster();
  e.library_root = tmp / "lib";
  SpotDocument doc = default_spot_document();
  json sp = json::parse(doc.spot_json);
  CHECK(sp["game"]["bb"] == 10);
  sp["game"]["rake"] = json::parse(R"({"pct":5,"cap":30,"cap_tiers":{"by":"saw_flop","tiers":[{"players_gte":2,"cap":15}]}})");
  doc.spot_json = sp.dump();
  CHECK(check_error(doc.spot_json).empty());
  Workspace ws(e, Settings{}, doc);
  TreeTabModel m(ws, Settings{}, ui.poster());
  // The cap the compiled tree uses, as the solver-configuration export writes it.
  auto cap_of = [](const std::string& spot) {
    const api::PioConfigText x = api::export_pio_config(spot);
    const size_t at = x.text.find("#Rake.Cap#");
    return at == std::string::npos ? std::string("?") : x.text.substr(at + 10, x.text.find('\n', at) - at - 10);
  };
  auto compiled_cap = [&] { return cap_of(ws.document().doc().spot_json); };
  CHECK(compiled_cap() == "15");
  CHECK(m.field("rake.cap").text == "15");  // the tier's cap, not the base 30
  CHECK(m.rake_structure_note().find("a cap of 1.5 bb") != std::string::npos &&
        m.rake_structure_note().find("editing it replaces the tiers") != std::string::npos);
  // Typing a cap: the one cap the solve uses; the tiers go.
  CHECK(m.edit("rake.cap", "20"));
  m.end_edit();
  const json rk = spot_of(ws.document().doc().spot_json)["game"]["rake"];
  CHECK(rk["cap"] == 20 && !rk.contains("cap_tiers") && rk["pct"] == 5);
  CHECK(m.field("rake.cap").text == "20" && compiled_cap() == "20");
  CHECK(m.rake_structure_note().starts_with("A heads-up pot's cap"));
  // Undo brings the tiers back, and the field shows their cap again.
  CHECK(ws.document().undo());
  m.sync();
  CHECK(m.field("rake.cap").text == "15" && compiled_cap() == "15");
  // Editing Rake % keeps the tiers.
  CHECK(m.edit("rake.pct", "4"));
  m.end_edit();
  CHECK(spot_of(ws.document().doc().spot_json)["game"]["rake"].contains("cap_tiers") && m.field("rake.cap").text == "15");
  // A tier only above two players: the base cap applies and is shown.
  sp["game"]["rake"]["cap_tiers"]["tiers"] = json::parse(R"([{"players_gte":3,"cap":25}])");
  doc.spot_json = sp.dump();
  Workspace ws2(e, Settings{}, doc);
  TreeTabModel m2(ws2, Settings{}, ui.poster());
  CHECK(m2.field("rake.cap").text == "30" && cap_of(doc.spot_json) == "30");
}

TEST(app_ua5_app_model_library_file) {
  test::TempDir tmp("ua5app");
  const AppPaths p = AppPaths::under(tmp / "cfg");
  CHECK(p.rake_file == tmp / "cfg" / "rake_structures.json");
  Settings st;
  st.files.library_root = (tmp / "lib").string();
  fs::create_directories(tmp / "cfg");
  CHECK(write_file_atomic(p.settings_file, st.to_json()));
  {
    ManualPoster ui;
    AppModel app(p, ui.poster(), "hu_postflop_stub");
    app.load();
    CHECK(app.rake_library().user().empty() && app.rake_library().file() == p.rake_file);
    CHECK(app.rake_library().put(tiered()).empty() && app.rake_library().save());
  }
  ManualPoster ui;
  AppModel app(p, ui.poster(), "hu_postflop_stub");
  app.load();
  CHECK(app.rake_library().user().size() == 1 && app.rake_library().user()[0].name == "Club 6-max");
  CHECK(app.load_errors().empty());
}
