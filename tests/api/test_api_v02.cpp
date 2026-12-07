// W1: the v0.2 contract additions to C1 (docs/design/gui_contracts.md §4). Compile and link checks for every
// new declaration, the category table and draw-class rule (implemented in W1), consistency of the E6 vectors
// (tests/fixtures/categories) with the table, the stubs' answers until E7b (E6's classifier and E9's queries
// answer since), and the shapes of the C7 v0.2 seeds (tests/fixtures/api/v02_*.json, category_defs.json).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "mini_json.hpp"

using namespace gs::api;
namespace tj = gs::test::json;

namespace {

const std::string kSrc = GPUSOLVER_SOURCE_DIR;

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

Progress wait_state(Job& j, JobState s) {
  Progress p;
  for (int i = 0; i < 5000; ++i) {
    p = j.progress(0);
    if (p.state == s) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

int find_key(const CategoryDefVec& v, const std::string& key) {
  for (const CategoryDef& d : v)
    if (d.key == key) return d.id;
  return -1;
}

}  // namespace

// The category table is the contract (gui_contracts.md §4.2): ids, keys and enum values pinned here.
TEST(api_v02_category_defs) {
  const CategoryDefs d = category_defs();
  CHECK(d.status.ok());
  CHECK(d.scheme == "nlhe/1");
  CHECK_EQ(int(d.made.size()), kNumMadeCategories);
  CHECK_EQ(int(d.draw_flags.size()), kNumDrawFlags);
  CHECK_EQ(int(d.draw_classes.size()), kNumDrawClasses);
  const char* made[] = {"nothing",   "king_high",  "ace_high",    "low_pair",       "underpair",
                        "third_pair", "second_pair", "pp_below_top_pair", "top_pair", "top_pair_top_kicker",
                        "overpair",  "two_pair",   "trips",       "set",            "straight",
                        "flush",     "fullhouse",  "top_fullhouse", "quads",        "straight_flush"};
  const char* flags[] = {"flush_draw",         "nut_flush_draw",         "backdoor_flush_draw", "8out_straight_draw",
                         "4out_straight_draw", "backdoor_straight_draw", "overcards"};
  const char* classes[] = {"no_draw",            "overcards",  "backdoor_draw",  "4out_straight_draw",
                           "8out_straight_draw", "flush_draw", "nut_flush_draw", "combo_draw"};
  for (int i = 0; i < kNumMadeCategories; ++i) {
    CHECK_EQ(d.made[size_t(i)].id, i);
    CHECK(d.made[size_t(i)].key == made[i]);
    CHECK(d.made[size_t(i)].kind == CategoryKind::kMade);
    CHECK(!d.made[size_t(i)].label.empty() && !d.made[size_t(i)].group.empty());
  }
  for (int i = 0; i < kNumDrawFlags; ++i) {
    CHECK_EQ(d.draw_flags[size_t(i)].id, i);
    CHECK(d.draw_flags[size_t(i)].key == flags[i]);
    CHECK(d.draw_flags[size_t(i)].kind == CategoryKind::kDrawFlag);
  }
  for (int i = 0; i < kNumDrawClasses; ++i) {
    CHECK_EQ(d.draw_classes[size_t(i)].id, i);
    CHECK(d.draw_classes[size_t(i)].key == classes[i]);
    CHECK(d.draw_classes[size_t(i)].kind == CategoryKind::kDrawClass);
  }
  // Enumerators and table agree.
  CHECK_EQ(find_key(d.made, "top_pair"), int(MadeCategory::kTopPair));
  CHECK_EQ(find_key(d.made, "pp_below_top_pair"), int(MadeCategory::kPocketBelowTopPair));
  CHECK_EQ(find_key(d.made, "straight_flush"), int(MadeCategory::kStraightFlush));
  CHECK_EQ(1 << find_key(d.draw_flags, "nut_flush_draw"), int(kDrawNutFlush));
  CHECK_EQ(1 << find_key(d.draw_flags, "8out_straight_draw"), int(kDraw8OutStraight));
  CHECK_EQ(1 << find_key(d.draw_flags, "overcards"), int(kDrawOvercards));
  CHECK_EQ(find_key(d.draw_classes, "combo_draw"), int(DrawClass::kComboDraw));
  CHECK_EQ(find_key(d.draw_classes, "backdoor_draw"), int(DrawClass::kBackdoor));
  // Pio's published names (gui_presentation.md §7 item 13) are flagged.
  for (const char* k : {"nothing", "king_high", "ace_high", "top_fullhouse", "quads", "straight_flush"})
    CHECK(d.made[size_t(find_key(d.made, k))].pio_name);
  CHECK(!d.made[size_t(find_key(d.made, "top_pair"))].pio_name);
}

TEST(api_v02_draw_class_of) {
  auto cls = [](uint16_t f) { return DrawClass(draw_class_of(f)); };
  CHECK(cls(0) == DrawClass::kNoDraw);
  CHECK(cls(kDrawOvercards) == DrawClass::kOvercards);
  CHECK(cls(kDrawBackdoorFlush) == DrawClass::kBackdoor);
  CHECK(cls(kDrawBackdoorStraight | kDrawOvercards) == DrawClass::kBackdoor);
  CHECK(cls(kDraw4OutStraight | kDrawBackdoorFlush | kDrawOvercards) == DrawClass::k4OutStraight);
  CHECK(cls(kDraw8OutStraight | kDraw4OutStraight) == DrawClass::k8OutStraight);
  CHECK(cls(kDrawFlush) == DrawClass::kFlushDraw);
  CHECK(cls(kDrawFlush | kDrawNutFlush) == DrawClass::kNutFlushDraw);
  CHECK(cls(kDrawFlush | kDraw4OutStraight) == DrawClass::kComboDraw);
  CHECK(cls(kDrawFlush | kDrawNutFlush | kDraw8OutStraight) == DrawClass::kComboDraw);
  CHECK(cls(kDrawNutFlush) == DrawClass::kNoDraw);  // malformed: nut without the flush bit is no flush draw
}

// The E6 board suite uses only keys of the table, and its draw classes follow draw_class_of.
TEST(api_v02_category_vectors_consistent) {
  const CategoryDefs d = category_defs();
  const tj::Value doc = tj::parse_file(kSrc + "/tests/fixtures/categories/vectors.json");
  CHECK(doc["scheme"].str == d.scheme);
  const tj::Value& vs = doc["vectors"];
  CHECK(vs.size() >= 30);
  std::set<std::string> made_seen;
  for (size_t i = 0; i < vs.size(); ++i) {
    const tj::Value& v = vs[i];
    CHECK(v["board"].str.size() >= 6 && v["board"].str.size() <= 10 && v["hand"].str.size() == 4);
    if (v["made"].type == tj::Value::Type::kNull) {
      CHECK(v["draws"].size() == 0);
      continue;
    }
    const int m = find_key(d.made, v["made"].str);
    if (m < 0) std::fprintf(stderr, "  vector %zu: unknown made key %s\n", i, v["made"].str.c_str());
    CHECK(m >= 0);
    made_seen.insert(v["made"].str);
    uint16_t flags = 0;
    int last_bit = -1;
    for (size_t k = 0; k < v["draws"].size(); ++k) {
      const int b = find_key(d.draw_flags, v["draws"][k].str);
      CHECK(b >= 0);
      CHECK(b > last_bit);  // bit order
      last_bit = b;
      if (b >= 0) flags = uint16_t(flags | (1u << b));
    }
    const int c = find_key(d.draw_classes, v["draw_class"].str);
    CHECK(c >= 0);
    if (c != draw_class_of(flags))
      std::fprintf(stderr, "  vector %zu (%s %s): draw class %s, draw_class_of gives %d\n", i,
                   v["board"].str.c_str(), v["hand"].str.c_str(), v["draw_class"].str.c_str(), draw_class_of(flags));
    CHECK_EQ(c, draw_class_of(flags));
  }
  CHECK_EQ(int(made_seen.size()), kNumMadeCategories);  // every made category has a vector
}

// The W1 stubs answered kUnsupported until E6 / E9 / E7b. E6's classifier and E9's queries answer
// (tests/api/test_api_e6.cpp, test_api_e9.cpp have their semantics); build_from_file is E7b's: a missing file
// fails the build with kIo in Progress::error since E7c (test_gsol_e7b.cpp, test_api_e7c.cpp have the rest).
TEST(api_v02_stubs) {
  Status st;
  Ref<Job, gs_api_job_release> job(job_create("hu_postflop_stub", st));
  CHECK(bool(job));
  CHECK(job->build_from_file("/nonexistent.isol", {}).ok());
  CHECK(wait_state(*job.p, JobState::kFailed).error.code == Code::kIo);
  job->build("", {});
  wait_state(*job.p, JobState::kReady);
  Ref<Solution, gs_api_solution_release> sol(job->solution());
  CHECK(bool(sol));
  RunoutQuery rq;
  rq.path_template = "X/B18/C/D*/X";
  rq.fields = kStrategy | kValues;
  rq.epoch = 7;
  RunoutReport rr = sol->runouts(rq);
  CHECK(rr.status.ok());  // E9
  CHECK(rr.template_path == rq.path_template && rr.rows.size() == 52);
  CHECK(sol->runouts("X/B18/C/D*/X", kStrategy).status.ok());
  sol->cancel_before(10);
  CHECK(sol->runouts(rq).status.code == Code::kCancelled);  // epoch 7 < watermark 10
  TreeOutline o = sol->outline("X/B18/C/D*", 2);
  CHECK(o.status.ok());  // E9
  CHECK(o.from_path == "X/B18/C/D*");
  CHECK(spot_outline("{}", "-", -1).status.code == Code::kInvalidArgument);  // E9: check_spot's first error
  // kLineFreq (E9): every header of the answer; -1 when not asked.
  NodeQuery q;
  q.path = "X/B18";
  q.fields = kStrategy | kReach | kLineFreq;
  q.epoch = 11;
  NavResult n = sol->navigate(q);
  CHECK(n.status.ok());
  CHECK(n.node.header.line_freq > 0 && n.node.header.line_freq < 1);
  for (const NodeHeader& h : n.line) CHECK(h.line_freq > 0 && h.line_freq <= 1);
  q.fields = kStrategy | kReach;
  n = sol->navigate(q);
  CHECK(n.node.header.line_freq == -1.0);
  for (const NodeHeader& h : n.line) CHECK(h.line_freq == -1.0);
  // Categories: E6's classifier answers (tests/api/test_api_e6.cpp has the details).
  Categories c = classify_board({0, 1, 2});
  CHECK(c.status.ok());
  CHECK_EQ(c.draw_class.size(), size_t(kNumCombos));
}

// The Store is real since E7b (tests/api/test_store.cpp); here: an empty library answers in the C11 shapes.
TEST(api_v02_store_empty_library) {
  Status st;
  const std::string root = (std::filesystem::temp_directory_path() / "gpusolver_v02_store").string();
  std::filesystem::remove_all(root);
  Ref<Store, gs_api_store_release> s(store_open(root, st));
  CHECK(st.ok() && bool(s));
  if (!s) return;
  CHECK(s->library_root() == root);
  CHECK(std::filesystem::exists(root + "/.index/index.sqlite"));
  const tj::Value l = tj::Parser(s->list_json(R"({"schema":"gs.store.query/1"})")).parse();
  CHECK(l["schema"].str == "gs.store.list/1" && l["status"]["code"].str == "ok" && l["total"].num == 0);
  const tj::Value g = tj::Parser(s->get_json("0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b")).parse();
  CHECK(g["status"]["code"].str == "not_found");
  const tj::Value tags = tj::Parser(s->tags_json()).parse();
  CHECK(tags["schema"].str == "gs.store.tags/1");
  CHECK(tags["status"]["code"].str == "ok" && tags["tags"].size() == 0);
  StoreScan sc = s->scan("");
  CHECK(sc.status.ok());
  CHECK(sc.added == 0 && sc.issues.empty());
  CHECK(s->add_file(root + "/x.isol").code == Code::kNotFound);
  CHECK(s->rescan().ok());
  CHECK(s->set_tags("0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b", {"srp"}).ok());
  CHECK(s->remove("0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b", false).code == Code::kNotFound);
  const tj::Value bad = tj::Parser(s->list_json("{")).parse();
  CHECK(bad["status"]["code"].str == "parse_error");
  std::filesystem::remove_all(root);
}

// kLoadBrowseOnly is a hint: it opens (as kLoadDefault until E7b); the probe reports the new fields.
TEST(api_v02_browse_only_open) {
  Status st;
  Ref<Job, gs_api_job_release> job(job_create("hu_postflop_stub", st));
  job->build("", {});
  wait_state(*job.p, JobState::kReady);
  Targets t;
  t.max_iterations = 12;
  t.target_metric = 0;
  job->go(t);
  wait_state(*job.p, JobState::kFinished);
  const std::string file = (std::filesystem::temp_directory_path() / "gpusolver_v02_browse.isol").string();
  const SaveResult r = job->save(file, SaveMode::kStandard);
  CHECK(r.status.ok());
  const SolutionProbe p = probe_solution(file);
  CHECK(p.status.ok());
  CHECK(p.solution_id == r.solution_id);
  CHECK(p.save_mode == "standard");
  CHECK(!p.resumable);
  CHECK(p.browse_bytes == p.open_bytes && p.browse_fits_ram == p.fits_ram);
  Ref<Solution, gs_api_solution_release> loaded(solution_open(file, kLoadBrowseOnly, st));
  CHECK(st.ok() && bool(loaded));
  if (loaded) {
    CHECK(!loaded->capabilities().resumable);
    NodeQuery q;
    q.path = "X";
    CHECK(loaded->navigate(q).status.ok());
  }
  CHECK(solution_open(file, 2, st) == nullptr);
  CHECK(st.code == Code::kUnsupported);
  std::remove(file.c_str());
}

// C7 v0.2 seeds (composed by tools/dump_fixtures from v0.1 queries on the stub): the shapes E9 answers.
TEST(api_v02_seed_shapes) {
  const std::string dir = kSrc + "/tests/fixtures/api/";
  {
    const tj::Value r = tj::parse_file(dir + "v02_runouts_X_B18_C_Dstar_X.json");
    CHECK(r["status"]["code"].str == "ok");
    CHECK(r["chance_path"].str == "X/B18/C");
    CHECK_EQ(int(r["rows"].size()), 52);
    double wsum = 0;
    int available = 0;
    for (size_t i = 0; i < r["rows"].size(); ++i) {
      const tj::Value& row = r["rows"][i];
      CHECK_EQ(int(row["card"].num), int(i));
      if (!row["available"].b) {
        CHECK(row["state"].str == "dead" && row["path"].str.empty() && row["action_freq"].size() == 0);
        continue;
      }
      ++available;
      wsum += row["weight"].num;
      CHECK(row["path"].str.rfind("X/B18/C/D", 0) == 0);
      CHECK_EQ(row["action_freq"].size(), r["actions"].size());
      CHECK_EQ(int(row["seat_combos"].size()), 2);
    }
    CHECK_EQ(available, 49);  // QsJh2h: three cards dead
    CHECK_NEAR(wsum, 1.0, 1e-5);
    CHECK_EQ(int(r["average"]["card"].num), -1);
    CHECK(r["average"]["path"].str == "X/B18/C/D*/X");
  }
  {
    const tj::Value o = tj::parse_file(dir + "v02_outline_root_d3.json");
    CHECK(o["status"]["code"].str == "ok");
    CHECK(o["from_path"].str == "-");
    CHECK(o["total_nodes"].num >= double(o["nodes"].size()));
    for (size_t i = 0; i < o["nodes"].size(); ++i) {
      const tj::Value& n = o["nodes"][i];
      CHECK(n["path"].str.find("D*") != std::string::npos || n["path"].str.find("/D") == std::string::npos);
      const int parent = int(n["parent"].num);
      CHECK(parent < int(i));
      if (parent >= 0) CHECK_EQ(int(n["depth"].num), int(o["nodes"][size_t(parent)]["depth"].num) + 1);
      CHECK(n["depth"].num <= 3);
    }
  }
  {
    const tj::Value l = tj::parse_file(dir + "v02_nav_line_freq_X_B18_C_D8d_X.json");
    const tj::Value& line = l["line"];
    CHECK(line.size() == 6);
    CHECK_NEAR(line[0]["line_freq"].num, 1.0, 1e-9);
    for (size_t i = 1; i < line.size(); ++i)
      CHECK(line[i]["line_freq"].num > 0 && line[i]["line_freq"].num <= line[i - 1]["line_freq"].num);
    CHECK_NEAR(l["node"]["header"]["line_freq"].num, line[line.size() - 1]["line_freq"].num, 0);
  }
  {
    const tj::Value d = tj::parse_file(dir + "category_defs.json");
    CHECK(d["scheme"].str == "nlhe/1");
    CHECK_EQ(int(d["made"].size()), kNumMadeCategories);
  }
}
