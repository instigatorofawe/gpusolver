// E8 facade, spot adapter, describe_tree and gs.sol/1 stored-tree tests (gui.md §4 E8, gui_contracts.md §4.7):
//  - check_spot canonicalizes tree.edits (empty list unchanged; edits change spot_key v1 & v2 deterministically)
//  - invalid edits rejected with path-specific JSON pointers (/tree/edits/<i>/<field>)
//  - describe_tree(), spot_outline(), estimate(), and Capabilities.tree_editing
//  - solve -> save (Standard & Full) -> probe -> open (default & browse-only) -> navigate / outline / continue
//    with edited trees and suit isomorphism
//  - opening an .isol whose stored tree section differs from spot defaults uses the stored tree section
//  - Pio config export warns when tree.edits is non-empty
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/canon.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_solution.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot.hpp"
#include "test_spot_util.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;
using gs::test_spot::read_file;
using gs::test_spot::source_path;

#define CHECK_STR_EQ(a, b)                                                                \
  do {                                                                                    \
    const std::string gs_x_ = (a), gs_y_ = (b);                                           \
    if (gs_x_ != gs_y_)                                                                   \
      ::gs::test::report(__FILE__, __LINE__,                                              \
                         "CHECK_STR_EQ(" #a "): \"" + gs_x_ + "\" vs \"" + gs_y_ + "\""); \
  } while (0)

namespace {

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
using JobRef = Ref<gs::api::Job, gs_api_job_release>;
using SolRef = Ref<gs::api::Solution, gs_api_solution_release>;

json s3() { return json::parse(read_file(source_path("schemas/examples/S3_QsJh2h.ispot")))["spot"]; }

json small_flop_spot() {
  return json::parse(
      R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
      R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
      R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
      R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
      R"("flop":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("turn":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
      R"("add_allin_spr":0,"force_allin_spr":0,"merging":0,"raise_cap":[2,1,0],"cap_mode":"limit"}})");
}

gs::api::Progress wait_state(gs::api::Job& j, gs::api::JobState target, double sec = 60) {
  gs::api::Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < sec) {
    p = j.progress(UINT64_MAX);
    if (p.state == target || p.state == gs::api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

gs::api::EngineOptions cpu_opts(bool iso = true, int threads = 2) {
  gs::api::EngineOptions o;
  o.threads = threads;
  o.engine_json = std::string(R"({"backend":"cpu","isomorphism":)") + (iso ? "true" : "false") + "}";
  return o;
}

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const char* prefix) {
#ifdef _WIN32
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(pid) + "_" + std::to_string(ts));
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string tmp_file(const std::string& name) {
  static const ScopedTempDir root("gpusolver_e8");
  return (root.dir / name).string();
}

const gs::api::Diagnostic* find_diag(const gs::api::DiagnosticVec& d, const std::string& ptr, int sev) {
  for (const auto& x : d)
    if (x.pointer == ptr && x.severity >= sev) return &x;
  return nullptr;
}

}  // namespace

TEST(api_e8_check_spot_normalization_and_spot_key) {
  // 1) Empty edit list keeps S3 spot_key v1 and v2 byte-identical.
  const json base = s3();
  const auto c0 = gs::api::check_spot(base.dump());
  CHECK(c0.status.ok());
  CHECK_STR_EQ(c0.spot_key, "1:394a6d0198e185f18cfc5174502304f8");
  const auto k2_0 = gs::api::spot_key_v2(base.dump());
  CHECK(k2_0.status.ok());

  json empty_explicit = base;
  empty_explicit["tree"]["edits"] = json::array();
  const auto c0b = gs::api::check_spot(empty_explicit.dump());
  CHECK(c0b.status.ok());
  CHECK_STR_EQ(c0b.normalized_json, c0.normalized_json);
  CHECK_STR_EQ(c0b.spot_key, c0.spot_key);

  // 2) Non-empty edits: normalized spot keeps canonical edits, changes spot_key v1 & v2 deterministically,
  //    and normalizing again is an exact fixed point!
  json e1 = base;
  e1["tree"]["edits"] = json::array({
      {{"op", "add_size"}, {"at", "BB:X/BTN:B18"}, {"size", "120c"}},
      {{"op", "remove_action"}, {"at", "X"}, {"action", "B18"}, {"note", "no small flop stab"}},
      {{"op", "replace_sizes"},
       {"at", "B18/C/D*"},
       {"bet", "50, 100"},
       {"seat", "BB"},
       {"streets", {"river", "turn"}},
       {"scope", "subtree"}},
      {{"op", "raise_cap"}, {"at", "B18/C/D*/X/B68"}, {"cap", 0}},
  });
  // Wait: edit 1 removes B18 at X AFTER edit 0 added 120c at X/B18 -> edit 0 runs first, then edit 1 removes
  // X/B18! Both are valid sequentially!
  const auto ce1 = gs::api::check_spot(e1.dump());
  CHECK(ce1.status.ok());
  CHECK(ce1.diagnostics.empty());  // no "ignored" warning!
  CHECK(ce1.spot_key != c0.spot_key);
  const auto k2_e1 = gs::api::spot_key_v2(e1.dump());
  CHECK(k2_e1.status.ok() && k2_e1.spot_key != k2_0.spot_key);

  // Idempotent normalization.
  const auto ce1_again = gs::api::check_spot(ce1.normalized_json);
  CHECK(ce1_again.status.ok());
  CHECK_STR_EQ(ce1_again.normalized_json, ce1.normalized_json);
  CHECK_STR_EQ(ce1_again.spot_key, ce1.spot_key);

  // Equivalent spellings (no seat prefixes, engine syntax, sorted streets, explicit scope) give the exact same
  // normalized JSON and spot_key.
  json e2 = base;
  e2["tree"]["syntax"] = "engine";
  for (const char* st : {"flop", "turn", "river"})
    for (json& row : e2["tree"]["sizes"][st]) {
      std::string b = row["bet"];
      if (!b.empty()) row["bet"] = b + "%";
    }
  e2["tree"]["edits"] = json::array({
      {{"op", "add_size"}, {"at", "X/B18"}, {"size", "120c"}},
      {{"op", "remove_action"}, {"at", "X"}, {"action", "B18"}, {"note", "no small flop stab"}},
      {{"op", "replace_sizes"},
       {"at", "B18/C/D*"},
       {"bet", "50%,100%"},
       {"seat", "BB"},
       {"streets", {"turn", "river"}}},  // omitted scope defaults to "subtree"
      {{"op", "raise_cap"}, {"at", "B18/C/D*/X/B68"}, {"cap", 0}},
  });
  const auto ce2 = gs::api::check_spot(e2.dump());
  CHECK(ce2.status.ok());
  CHECK_STR_EQ(ce2.normalized_json, ce1.normalized_json);
  CHECK_STR_EQ(ce2.spot_key, ce1.spot_key);

  // Normalized streets omits ["flop","turn","river"] identically to absent streets.
  json e3a = small_flop_spot(), e3b = small_flop_spot();
  e3a["tree"]["edits"] = json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "33"}}});
  e3b["tree"]["edits"] =
      json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "33"}, {"streets", {"river", "flop", "turn"}}}});
  CHECK_STR_EQ(gs::api::check_spot(e3a.dump()).spot_key, gs::api::check_spot(e3b.dump()).spot_key);

  // Non-unit chip_unit works with Nc edits.
  json cu = small_flop_spot();
  cu["game"]["chip_unit"] = 0.5;
  cu["start"]["pot"] = 20.0;
  cu["players"][0]["stack"] = 50.0;
  cu["players"][1]["stack"] = 50.0;
  cu["tree"]["edits"] = json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "7.5c"}}});
  const auto ccu = gs::api::check_spot(cu.dump());
  CHECK(ccu.status.ok());
  const auto desc = gs::api::describe_tree(cu.dump(), "-", 1);
  CHECK(desc.status.ok());
  // 7.5c / 0.5 = 15 engine chips (pot 40 engine chips -> 50% = B20), so root has X, B15, B20!
  CHECK_EQ(desc.outline.nodes[0].actions.size(), size_t(3));
  CHECK_STR_EQ(desc.outline.nodes[0].actions[1].token, "B15");
  CHECK_STR_EQ(desc.outline.nodes[0].actions[2].token, "B20");
}

TEST(api_e8_invalid_edits_diagnostics) {
  struct Case {
    const char* name;
    json edits;
    std::string ptr;
    std::function<void(json&)> prep = nullptr;
  };
  const std::vector<Case> cases = {
      {"edits not array", json::object(), "/tree/edits"},
      {"edit not object", json::array({123}), "/tree/edits/0"},
      {"missing op", json::array({{{"at", "-"}}}), "/tree/edits/0/op"},
      {"unknown op", json::array({{{"op", "insert"}, {"at", "-"}}}), "/tree/edits/0/op"},
      {"missing at", json::array({{{"op", "add_size"}, {"size", "50"}}}), "/tree/edits/0/at"},
      {"concrete card in at", json::array({{{"op", "add_size"}, {"at", "X/B20/C/D8d"}, {"size", "50"}}}),
       "/tree/edits/0/at"},
      {"non-canonical at", json::array({{{"op", "add_size"}, {"at", "X/b20"}, {"size", "50"}}}), "/tree/edits/0/at"},
      {"unknown seat prefix", json::array({{{"op", "add_size"}, {"at", "SB:X"}, {"size", "50"}}}), "/tree/edits/0/at"},
      {"wrong actor seat prefix", json::array({{{"op", "add_size"}, {"at", "BTN:X"}, {"size", "50"}}}),
       "/tree/edits/0/at"},
      {"nonexistent path", json::array({{{"op", "add_size"}, {"at", "X/B999"}, {"size", "50"}}}), "/tree/edits/0/at"},
      {"chance node for add_size", json::array({{{"op", "add_size"}, {"at", "X/X"}, {"size", "50"}}}),
       "/tree/edits/0/at"},
      {"terminal node for remove_action", json::array({{{"op", "remove_action"}, {"at", "B20/F"}, {"action", "B20"}}}),
       "/tree/edits/0/at"},
      {"deleted path in second edit",
       json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "B20"}},
                    {{"op", "add_size"}, {"at", "B20"}, {"size", "a"}}}),
       "/tree/edits/1/at"},
      {"empty size", json::array({{{"op", "add_size"}, {"at", "-"}, {"size", ""}}}), "/tree/edits/0/size"},
      {"multiple sizes in add_size", json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "33, 75"}}}),
       "/tree/edits/0/size"},
      {"bad size syntax", json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "7q"}}}), "/tree/edits/0/size"},
      {"raise-only size at opening node", json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "3x"}}}),
       "/tree/edits/0/size"},
      {"bad chip_unit constant", json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "2.3c"}}}),
       "/tree/edits/0/size"},
      {"remove X forbidden", json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "X"}}}),
       "/tree/edits/0/action"},
      {"remove nonexistent action", json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "B99"}}}),
       "/tree/edits/0/action"},
      {"remove last legal action", json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "B20"}}}),
       "/tree/edits/0/action", [](json& s) { s["tree"]["force_flop"] = "oop_bet"; }},
      {"replace_sizes missing bet and raise", json::array({{{"op", "replace_sizes"}, {"at", "-"}}}), "/tree/edits/0"},
      {"replace_sizes bad bet", json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "3x"}}}),
       "/tree/edits/0/bet"},
      {"replace_sizes bad raise", json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"raise", "1.5x"}}}),
       "/tree/edits/0/raise"},
      {"replace_sizes unknown seat", json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "50"}, {"seat", "SB"}}}),
       "/tree/edits/0/seat"},
      {"replace_sizes bad street",
       json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "50"}, {"streets", {"preflop"}}}}),
       "/tree/edits/0/streets"},
      {"replace_sizes dup street",
       json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "50"}, {"streets", {"turn", "turn"}}}}),
       "/tree/edits/0/streets"},
      {"replace_sizes bad scope",
       json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "50"}, {"scope", "all"}}}), "/tree/edits/0/scope"},
      {"replace_sizes node on chance",
       json::array({{{"op", "replace_sizes"}, {"at", "X/X"}, {"bet", "50"}, {"scope", "node"}}}), "/tree/edits/0/at"},
      {"replace_sizes subtree on terminal",
       json::array({{{"op", "replace_sizes"}, {"at", "B20/F"}, {"bet", "50"}, {"scope", "subtree"}}}),
       "/tree/edits/0/at"},
      {"raise_cap negative", json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", -1}}}), "/tree/edits/0/cap"},
      {"raise_cap huge uint64", json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", uint64_t(-1)}}}),
       "/tree/edits/0/cap"},
      {"raise_cap boolean", json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", true}}}), "/tree/edits/0/cap"},
      {"raise_cap on chance", json::array({{{"op", "raise_cap"}, {"at", "X/X"}, {"cap", 0}}}), "/tree/edits/0/at"},
      {"add_size facing all-in",
       json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "a"}},
                    {{"op", "add_size"}, {"at", "A100"}, {"size", "a"}}}),
       "/tree/edits/1/at"},
      {"replace_sizes raise exceeds kMaxActions",
       json::array({{{"op", "replace_sizes"},
                     {"at", "-"},
                     {"bet", "50"},
                     {"raise", "20c,21c,22c,23c,24c,25c,26c,27c,28c,29c,30c,31c,32c,33c,34c"}}}),
       "/tree/edits/0/raise"},
      {"unknown extra member", json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", 1}, {"extra", 1}}}),
       "/tree/edits/0/extra"},
      {"non-string note", json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", 1}, {"note", 42}}}),
       "/tree/edits/0/note"},
  };

  for (const Case& tc : cases) {
    json s = small_flop_spot();
    if (tc.prep) tc.prep(s);
    s["tree"]["edits"] = tc.edits;
    const auto c = gs::api::check_spot(s.dump());
    const bool ok = !c.status.ok() && find_diag(c.diagnostics, tc.ptr, 2) != nullptr;
    if (!ok) {
      std::fprintf(stderr, "  case \"%s\" expected error at %s, got status=%d loc=%s\n", tc.name, tc.ptr.c_str(),
                   int(c.status.code), c.status.location.c_str());
    }
    CHECK(ok);
  }

  // gs.spotdoc/1 envelope prefixes edit diagnostic pointers with "/spot".
  json doc = {{"schema", "gs.spotdoc/1"}, {"spot", small_flop_spot()}};
  doc["spot"]["tree"]["edits"] = json::array({{{"op", "remove_action"}, {"at", "-"}, {"action", "B999"}}});
  const auto dc = gs::api::check_spot(doc.dump());
  CHECK(!dc.status.ok());
  CHECK(find_diag(dc.diagnostics, "/spot/tree/edits/0/action", 2) != nullptr);
  CHECK_STR_EQ(dc.status.location, "/spot/tree/edits/0/action");
}

TEST(api_e8_describe_tree_outline_estimate_and_caps) {
  // Capabilities.tree_editing is true on hu_postflop.
  const auto es = gs::api::engines();
  CHECK(!es.empty() && es[0].caps.tree_editing);

  json s = small_flop_spot();
  const auto d_base = gs::api::describe_tree(s.dump());
  CHECK(d_base.status.ok());
  CHECK_EQ(d_base.total_nodes, d_base.decision_nodes + d_base.chance_nodes + d_base.fold_nodes + d_base.showdown_nodes);
  CHECK_EQ(d_base.streets.size(), size_t(3));
  CHECK_EQ(d_base.outline.total_nodes, d_base.total_nodes);
  CHECK_EQ(int64_t(d_base.outline.nodes.size()), d_base.total_nodes);
  CHECK(d_base.max_depth > 0);

  // Add an edit: remove B20 at root, add 100% (B40) at X, cap turn raises at X/X/D*/B20 to 0.
  s["tree"]["edits"] = json::array({
      {{"op", "remove_action"}, {"at", "-"}, {"action", "B20"}},
      {{"op", "add_size"}, {"at", "X"}, {"size", "100"}},
      {{"op", "raise_cap"}, {"at", "X/X/D*/B20"}, {"cap", 0}},
  });
  const auto d_ed = gs::api::describe_tree(s.dump());
  CHECK(d_ed.status.ok());
  CHECK(d_ed.total_nodes != d_base.total_nodes);
  CHECK(d_ed.spot_key != d_base.spot_key);
  // Matches spot_outline and estimate.
  const auto out = gs::api::spot_outline(s.dump(), "-", 2);
  const auto d_sub = gs::api::describe_tree(s.dump(), "-", 2);
  CHECK(out.status.ok() && d_sub.status.ok());
  CHECK_EQ(out.nodes.size(), d_sub.outline.nodes.size());
  CHECK_EQ(out.total_nodes, d_ed.total_nodes);
  CHECK_EQ(d_sub.outline.nodes[0].actions.size(), size_t(1));  // only X at root
  CHECK_STR_EQ(d_sub.outline.nodes[0].actions[0].token, "X");

  // estimate() matches real CpuSolver::arena_bytes() on the edited tree!
  const auto est = gs::api::estimate(s.dump(), cpu_opts(true));
  CHECK(est.status.ok());
  CHECK_EQ(est.streets.size(), size_t(3));
  for (size_t i = 0; i < 3; ++i) CHECK_EQ(est.streets[i].decisions, d_ed.streets[i].decisions);
  const gs::spot::HuSpot hs = gs::spot::compile(s.dump());
  const gs::ActionTree tree(hs.tree);
  gs::CpuSolverOptions co;
  co.use_isomorphism = true;
  co.num_threads = 2;
  gs::CpuSolver solver(tree, hs.board, hs.hands, co);
  CHECK_EQ(uint64_t(solver.arena_bytes()), est.bytes);

  // Error propagation on describe_tree.
  CHECK(gs::api::describe_tree("{}").status.code == gs::api::Code::kInvalidArgument);
  CHECK(gs::api::describe_tree(s.dump(), "B20", -1).status.code == gs::api::Code::kNotFound);  // B20 was removed!
}

TEST(api_e8_save_open_continue_and_stored_tree_truth) {
  // Small two-tone flop with all 4 edit ops and suit isomorphism ON:
  // QsJh2h -> 8d and 8c are isomorphic on the turn; edits on template paths apply to BOTH!
  json s = small_flop_spot();
  s["tree"]["edits"] = json::array({
      {{"op", "add_size"}, {"at", "-"}, {"size", "100"}, {"note", "add pot flop lead"}},
      {{"op", "remove_action"}, {"at", "X"}, {"action", "B20"}},
      {{"op", "replace_sizes"}, {"at", "X/X/D*"}, {"bet", "100"}, {"streets", {"turn"}}, {"scope", "subtree"}},
      {{"op", "raise_cap"}, {"at", "B40"}, {"cap", 0}},
  });
  const std::string spot_str = s.dump();
  const auto chk = gs::api::check_spot(spot_str);
  CHECK(chk.status.ok());

  const std::string f_std = tmp_file("e8_std.isol");
  const std::string f_full = tmp_file("e8_full.isol");
  const std::string f_cont = tmp_file("e8_cont.isol");
  const std::string f_strip = tmp_file("e8_stripped_spot.isol");

  gs::api::Status st;
  gs::api::NavResult live_root, live_iso_turn, live_b40;
  gs::api::TreeOutline live_outline;
  {
    JobRef job(gs::api::job_create("hu_postflop", st));
    CHECK(st.ok() && bool(job));
    CHECK(job->build(spot_str, cpu_opts(true, 2)).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kReady).state == gs::api::JobState::kReady);

    gs::api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 8;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kFinished).state == gs::api::JobState::kFinished);

    SolRef sol(job->solution());
    CHECK(bool(sol) && sol->capabilities().tree_editing);
    gs::api::NodeQuery q;
    q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues;
    q.path = "-";
    live_root = sol->navigate(q);
    CHECK(live_root.status.ok());
    CHECK_EQ(live_root.node.header.actions.size(), size_t(3));  // X, B20, B40
    CHECK_STR_EQ(live_root.node.header.actions[2].token, "B40");

    // Isomorphic turn card 8d (resolved to 8c): inherits replace_sizes(bet=100% -> B40 at pot 40)!
    q.path = "X/X/D8d";
    live_iso_turn = sol->navigate(q);
    CHECK(live_iso_turn.status.ok());
    CHECK_STR_EQ(live_iso_turn.node.resolved_path, "X/X/D8c");
    CHECK_EQ(live_iso_turn.node.header.actions.size(), size_t(2));
    CHECK_STR_EQ(live_iso_turn.node.header.actions[1].token, "B40");  // 100% of 40 (not 50% B20)

    // raise_cap 0 at B40: only F, C!
    q.path = "B40";
    live_b40 = sol->navigate(q);
    CHECK(live_b40.status.ok() && live_b40.node.header.actions.size() == 2);

    live_outline = sol->outline("-", -1);
    CHECK(live_outline.status.ok());

    CHECK(job->save(f_std, gs::api::SaveMode::kStandard).status.ok());
    CHECK(job->save(f_full, gs::api::SaveMode::kFull).status.ok());
  }

  // Reopen Standard (both default and browse-only): strategies, EVs, outline, and isomorphic turn match!
  for (int32_t mode : {gs::api::kLoadDefault, gs::api::kLoadBrowseOnly}) {
    const auto pr = gs::api::probe_solution(f_std);
    CHECK(pr.status.ok() && pr.open_bytes > 0 && pr.browse_bytes > 0 && pr.browse_bytes < pr.open_bytes);
    SolRef loaded(gs::api::solution_open(f_std, mode, st));
    CHECK(st.ok() && bool(loaded));
    if (!loaded) continue;
    CHECK(loaded->capabilities().tree_editing);
    gs::api::NodeQuery q;
    q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues;
    q.path = "-";
    const auto r = loaded->navigate(q);
    CHECK(r.status.ok() && r.node.header.actions.size() == 3);
    CHECK_STR_EQ(r.node.header.actions[2].token, "B40");
    CHECK_NEAR(r.node.seat_ev[0], live_root.node.seat_ev[0], 1e-4 * 40);
    CHECK_NEAR(r.node.seat_ev[1], live_root.node.seat_ev[1], 1e-4 * 40);
    for (size_t i = 0; i < live_root.node.strategy.size(); ++i)
      CHECK(std::fabs(r.node.strategy[i] - live_root.node.strategy[i]) <= 1.0 / 65535 + 1e-5);

    q.path = "X/X/D8d";
    const auto rt = loaded->navigate(q);
    CHECK(rt.status.ok());
    CHECK_STR_EQ(rt.node.resolved_path, "X/X/D8c");
    CHECK_EQ(rt.node.header.actions.size(), size_t(2));
    CHECK_STR_EQ(rt.node.header.actions[1].token, "B40");

    // X/B20 was removed by edit 1: not found on loaded solution either!
    q.path = "X/B20";
    CHECK(loaded->navigate(q).status.code == gs::api::Code::kNotFound);

    const auto lo = loaded->outline("-", -1);
    CHECK(lo.status.ok() && lo.total_nodes == live_outline.total_nodes);
    CHECK_EQ(lo.nodes.size(), live_outline.nodes.size());
  }

  // Continue Full save on edited tree via Job::build_from_file.
  {
    JobRef job(gs::api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(f_full, cpu_opts(true, 2)).ok());
    const auto ready = wait_state(*job.p, gs::api::JobState::kReady);
    CHECK(ready.state == gs::api::JobState::kReady && ready.iteration == 8);
    gs::api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 12;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kFinished).state == gs::api::JobState::kFinished);
    CHECK(job->save(f_cont, gs::api::SaveMode::kStandard).status.ok());
    SolRef sol(job->solution());
    gs::api::NodeQuery q;
    q.path = "X/X/D8d";
    const auto rt = sol->navigate(q);
    CHECK(rt.status.ok() && rt.node.header.actions.size() == 2 && rt.node.header.actions[1].token == "B40");
  }

  // Stored-tree truth test: write a valid .isol whose stored `tree` section is the edited tree,
  // while the header's `spot` has `tree.edits = []` (default unedited sizes!).
  // Reopening MUST use the stored `tree` section, NOT rebuild from spot defaults!
  {
    const gs::spot::HuSpot hs_ed = gs::spot::compile(spot_str);
    const gs::ActionTree tree_ed(hs_ed.tree);
    gs::CpuSolverOptions co;
    co.use_isomorphism = true;
    co.num_threads = 2;
    gs::CpuSolver solver(tree_ed, hs_ed.board, hs_ed.hands, co);
    solver.iterate(6);

    json unedited_spot = small_flop_spot();
    unedited_spot["tree"]["edits"] = json::array();
    gs::solfile::StandardInput in;
    in.solver = &solver;
    in.isomorphism = true;
    in.spot_json = gs::api::check_spot(unedited_spot.dump()).normalized_json;
    in.solution_id = "0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b";
    CHECK(gs::solfile::save_standard(f_strip, in).status.ok());

    const auto pr = gs::api::probe_solution(f_strip);
    CHECK(pr.status.ok() && pr.open_bytes > 0);
    SolRef loaded(gs::api::solution_open(f_strip, gs::api::kLoadDefault, st));
    CHECK(st.ok() && bool(loaded));
    if (loaded) {
      // Stored tree has B40 at root (added by edit), no B20 at X (removed), and B40 at X/X/D8d (replaced),
      // even though the header's spot JSON has edits=[]!
      gs::api::NodeQuery q;
      q.path = "-";
      const auto r = loaded->navigate(q);
      CHECK(r.status.ok() && r.node.header.actions.size() == 3);
      CHECK_STR_EQ(r.node.header.actions[2].token, "B40");

      q.path = "X/B20";
      CHECK(loaded->navigate(q).status.code == gs::api::Code::kNotFound);

      q.path = "X/X/D8d";
      const auto rt = loaded->navigate(q);
      CHECK(rt.status.ok() && rt.node.header.actions.size() == 2);
      CHECK_STR_EQ(rt.node.header.actions[1].token, "B40");

      // Solution::outline also reflects the stored tree section!
      const auto lo = loaded->outline("-", -1);
      CHECK(lo.status.ok() && lo.total_nodes == int64_t(tree_ed.size()));
      CHECK_EQ(lo.nodes[0].actions.size(), size_t(3));
      CHECK_STR_EQ(lo.nodes[0].actions[2].token, "B40");
    }
  }

  for (const auto& f : {f_std, f_full, f_cont, f_strip}) std::remove(f.c_str());
}

TEST(api_e8_pio_export_warns_edits) {
  json s = small_flop_spot();
  s["tree"]["edits"] = json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "100"}}});
  const auto ex = gs::api::export_pio_config(s.dump());
  CHECK(ex.status.ok());
  CHECK(find_diag(ex.diagnostics, "/tree/edits", 1) != nullptr);
}

// M3: edit `note` is display-only (excluded from normalized_json and spot_key v1 & v2), trimmed, whitespace-only dropped.
TEST(api_e8_edit_note_excluded_from_spot_key_m3) {
  const json base = s3();
  auto with_note = [&](std::optional<std::string> note) {
    json s = base;
    json e = {{"op", "remove_action"}, {"at", "X"}, {"action", "B18"}};
    if (note) e["note"] = *note;
    s["tree"]["edits"] = json::array({e});
    return s;
  };
  const auto c_none = gs::api::check_spot(with_note(std::nullopt).dump());
  const auto c_hello = gs::api::check_spot(with_note("hello").dump());
  const auto c_padded = gs::api::check_spot(with_note("  hello  ").dump());
  const auto c_blank = gs::api::check_spot(with_note("   ").dump());
  CHECK(c_none.status.ok() && c_hello.status.ok() && c_padded.status.ok() && c_blank.status.ok());

  // All four must produce the exact same spot_key v1, spot_key v2, and normalized_json (without `note`).
  CHECK_STR_EQ(c_hello.spot_key, c_none.spot_key);
  CHECK_STR_EQ(c_padded.spot_key, c_none.spot_key);
  CHECK_STR_EQ(c_blank.spot_key, c_none.spot_key);
  CHECK_STR_EQ(c_hello.normalized_json, c_none.normalized_json);
  CHECK_STR_EQ(c_padded.normalized_json, c_none.normalized_json);
  CHECK_STR_EQ(c_blank.normalized_json, c_none.normalized_json);
  const json norm = json::parse(c_padded.normalized_json);
  CHECK(!norm["tree"]["edits"][0].contains("note"));

  const auto k2_none = gs::api::spot_key_v2(with_note(std::nullopt).dump());
  const auto k2_hello = gs::api::spot_key_v2(with_note("hello").dump());
  const auto k2_padded = gs::api::spot_key_v2(with_note("  hello  ").dump());
  const auto k2_blank = gs::api::spot_key_v2(with_note("   ").dump());
  CHECK(k2_none.status.ok() && k2_hello.status.ok() && k2_padded.status.ok() && k2_blank.status.ok());
  CHECK_STR_EQ(k2_hello.spot_key, k2_none.spot_key);
  CHECK_STR_EQ(k2_padded.spot_key, k2_none.spot_key);
  CHECK_STR_EQ(k2_blank.spot_key, k2_none.spot_key);
}

// M2, m2, nit via check_spot: pruned-below-limit spot accepted; node-scope no-op replace_sizes returns /tree/edits/0;
// add_size subtree expansion failure reports at /tree/edits/0/size.
TEST(api_e8_check_spot_m2_m2minor_and_nit) {
  // M2: spot whose unedited tree exceeds 1M nodes is rejected, but with an edit pruning it below 1M is accepted!
  {
    json big = s3();
    for (const char* st : {"flop", "turn", "river"})
      for (json& row : big["tree"]["sizes"][st]) {
        row["bet"] = "20, 25, 33, 50, 75, 100, 125, 150";
        row["raise"] = "2.5x, 3x, 4x";
      }
    big["tree"]["add_allin_spr"] = 0;
    big["tree"]["force_allin_spr"] = 0;
    big["tree"]["merging"] = 0;
    big["tree"]["raise_cap"] = json::array({3, 3, 3});
    big["tree"]["cap_mode"] = "nl";
    CHECK(!gs::api::check_spot(big.dump()).status.ok());

    json pruned = big;
    pruned["tree"]["edits"] = json::array({{{"op", "replace_sizes"}, {"at", "-"}, {"bet", "50"}, {"raise", "3x"}}});
    const auto cp = gs::api::check_spot(pruned.dump());
    CHECK(cp.status.ok());
  }

  // m2: node-scope replace_sizes matching nothing -> error at /tree/edits/0.
  {
    const std::vector<json> bad_node_replaces = {
        {{"op", "replace_sizes"}, {"at", "-"}, {"bet", "75"}, {"seat", "BTN"}, {"scope", "node"}},
        {{"op", "replace_sizes"}, {"at", "-"}, {"bet", "75"}, {"streets", {"river"}}, {"scope", "node"}},
        {{"op", "replace_sizes"}, {"at", "B20"}, {"bet", "75"}, {"scope", "node"}},
        {{"op", "replace_sizes"}, {"at", "-"}, {"raise", "2x"}, {"scope", "node"}},
    };
    for (const json& ed : bad_node_replaces) {
      json s = small_flop_spot();
      s["tree"]["edits"] = json::array({ed});
      const auto r = gs::api::check_spot(s.dump());
      CHECK(!r.status.ok());
      CHECK(find_diag(r.diagnostics, "/tree/edits/0", 2) != nullptr);
    }
  }

  // Nit: add_size whose child subtree fails expansion (kMaxActions overflow) reports at /tree/edits/0/size.
  {
    json s = json::parse(
        R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
        R"("players":[{"id":"BB","role":"OOP","stack":10000},{"id":"BTN","role":"IP","stack":10000}],)"
        R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
        R"("ranges":{"BB":"AA,KK","BTN":"QQ,JJ"},)"
        R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[)"
        R"({"seat":"BB","bet":"10","raise":"50,60,70,80,90,100,110,120,130,140,150,160,170,180"},)"
        R"({"seat":"BTN","bet":"10","raise":"50,60,70,80,90,100,110,120,130,140,150,160,170,180"}]},)"
        R"("add_allin_spr":3.0,"force_allin_spr":0,"merging":0,"raise_cap":[1,1,1],"cap_mode":"limit"}})");
    CHECK(gs::api::check_spot(s.dump()).status.ok());
    s["tree"]["edits"] = json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "2000c"}}});
    const auto r = gs::api::check_spot(s.dump());
    CHECK(!r.status.ok());
    CHECK(find_diag(r.diagnostics, "/tree/edits/0/size", 2) != nullptr);
  }
}

// m3 & m4: crafted mislabeled .isol (with valid recomputed tree fingerprint) is rejected; valid opened Solution's
// outline reuses the backend's in-memory tree without re-reading the file (survives file unlink/overwrite).
TEST(api_e8_crafted_isol_rejected_and_outline_reuses_backend_m3_m4) {
  const std::string f_ok = tmp_file("m4_ok.isol");
  const std::string f_amt = tmp_file("m3_amt.isol");
  const std::string f_allin = tmp_file("m3_allin.isol");
  const std::string f_swap = tmp_file("m3_swap.isol");

  json spot = small_flop_spot();
  spot["tree"]["edits"] = json::array({{{"op", "add_size"}, {"at", "-"}, {"size", "100"}}});
  const gs::spot::HuSpot hs = gs::spot::compile(spot.dump());
  const gs::ActionTree tree(hs.tree);
  gs::CpuSolverOptions co;
  co.use_isomorphism = true;
  co.num_threads = 2;
  gs::CpuSolver solver(tree, hs.board, hs.hands, co);
  solver.iterate(4);

  gs::solfile::StandardInput in;
  in.solver = &solver;
  in.isomorphism = true;
  in.spot_json = gs::api::check_spot(spot.dump()).normalized_json;
  in.solution_id = "0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2c";
  CHECK(gs::solfile::save_standard(f_ok, in).status.ok());

  // m4: open solution, then overwrite/unlink the file on disk BEFORE calling outline() -> must still succeed
  // with the exact stored tree (reusing LoadedSolution's in-memory ActionTree & Navigator).
  gs::api::Status st;
  {
    SolRef loaded(gs::api::solution_open(f_ok, gs::api::kLoadBrowseOnly, st));
    CHECK(st.ok() && bool(loaded));
    // Read bytes first for m3 crafting below, then remove the file on disk before outline().
    std::ifstream ifs(f_ok, std::ios::binary);
    const std::string raw((std::istreambuf_iterator<char>(ifs)), {});
    ifs.close();
    std::remove(f_ok.c_str());

    const auto o = loaded->outline("-", 1);
    CHECK(o.status.ok() && o.total_nodes == int64_t(tree.size()));
    CHECK_EQ(o.nodes[0].actions.size(), size_t(3));
    CHECK_STR_EQ(o.nodes[0].actions[2].token, "B40");

    // m3: craft corrupted copies with recomputed tree.fingerprint in header -> probe_solution & solution_open fail.
    const gs::solfile::FileInfo fi = [&]() {
      std::ofstream(f_ok, std::ios::binary) << raw;
      return gs::solfile::read_info(f_ok);
    }();
    const gs::solfile::SectionRef* ts = fi.find("tree");
    CHECK(ts != nullptr);
    const uint64_t toff = fi.data_start + ts->offset;
    const uint64_t tlen = ts->length;
    const std::string old_fp = fi.header["tree"]["fingerprint"].as_string("tree.fingerprint");

    auto write_mutated = [&](const std::string& path, auto mutate_fn) {
      std::string bytes = raw;
      mutate_fn(bytes, toff);
      const std::string new_fp = gs::solfile::fingerprint(bytes.substr(size_t(toff), size_t(tlen)));
      const size_t pos = bytes.find(old_fp);
      CHECK(pos != std::string::npos && new_fp.size() == old_fp.size());
      bytes.replace(pos, old_fp.size(), new_fp);
      std::ofstream(path, std::ios::binary) << bytes;
    };

    // Locate first kBet record (offset 4 + 32*i: action byte at +7, amount i32 at +12, child_index u8 at +10).
    uint32_t nrec = 0;
    std::memcpy(&nrec, raw.data() + toff, 4);
    size_t bet_i = 0;
    std::vector<size_t> root_kids;
    for (size_t i = 0; i < nrec; ++i) {
      const size_t roff = size_t(toff) + 4 + 32 * i;
      uint32_t parent = 0;
      std::memcpy(&parent, raw.data() + roff, 4);
      const uint8_t act = static_cast<uint8_t>(raw[roff + 7]);
      if (parent == 0) root_kids.push_back(i);
      if (bet_i == 0 && act == uint8_t(gs::ActionKind::kBet)) bet_i = i;
    }
    CHECK(bet_i > 0 && root_kids.size() >= 2);

    write_mutated(f_amt, [&](std::string& b, uint64_t off) {
      int32_t amt = 0;
      std::memcpy(&amt, b.data() + off + 4 + 32 * bet_i + 12, 4);
      amt += 1;
      std::memcpy(b.data() + off + 4 + 32 * bet_i + 12, &amt, 4);
    });
    write_mutated(f_allin, [&](std::string& b, uint64_t off) {
      b[size_t(off) + 4 + 32 * bet_i + 7] = static_cast<char>(gs::ActionKind::kAllIn);
    });
    write_mutated(f_swap, [&](std::string& b, uint64_t off) {
      const size_t a = size_t(off) + 4 + 32 * root_kids[0] + 10;
      const size_t c = size_t(off) + 4 + 32 * root_kids[1] + 10;
      std::swap(b[a], b[c]);
    });

    for (const std::string& bad_f : {f_amt, f_allin, f_swap}) {
      CHECK(gs::api::probe_solution(bad_f).status.code == gs::api::Code::kFormat);
      gs::api::Status ost;
      SolRef s(gs::api::solution_open(bad_f, gs::api::kLoadBrowseOnly, ost));
      CHECK(!s && ost.code == gs::api::Code::kFormat);
    }
  }

  for (const auto& f : {f_ok, f_amt, f_allin, f_swap}) std::remove(f.c_str());
}

// E8b: bet-size provenance through describe_tree, spot_outline, live Job::solution()->outline,
// Standard/Full save/load, Save As, build_from_file resume, and older files without tree_provenance.
TEST(api_e8b_bet_size_provenance_and_save_load_roundtrip) {
  auto eq_src = [](const gs::api::SizeSource& a, const gs::api::SizeSource& b) {
    return a.kind == b.kind && a.street == b.street && a.seat == b.seat && a.expr == b.expr &&
           a.merged == b.merged && a.original_amount == b.original_amount && a.edit_index == b.edit_index &&
           a.clamped_min == b.clamped_min;
  };
  auto eq_prov = [&](const gs::api::ActionProvenance& a, const gs::api::ActionProvenance& b) {
    if (a.merging_threshold != b.merging_threshold || a.sources.size() != b.sources.size()) return false;
    for (size_t i = 0; i < a.sources.size(); ++i)
      if (!eq_src(a.sources[i], b.sources[i])) return false;
    return true;
  };
  auto find_outline_node = [](const gs::api::TreeOutline& o, const std::string& path) -> const gs::api::OutlineNode* {
    for (const auto& n : o.nodes)
      if (n.path == path) return &n;
    return nullptr;
  };

  // Turn spot (pot 100, stack 400):
  //  - OOP turn bet "50, 50c, 45" with merging 0.15 -> B50 from "50" & "50c" direct + "45" merged!
  //  - IP turn raise "2.8x, 45, e" -> R162 from "e" direct + "2.8x" & "45" merged!
  //  - Edit 0: add_size "75" at "-" -> B75 (kEditAddSize, edit_index 0, expr "75")!
  //  - Edit 1: replace_sizes "70" at "X" (scope node) with allin_threshold_pct_stack = 67 -> A400? Wait:
  //    at stack 400, 67% = 268, so "300" (300 chips > 268) becomes A400 via kAllInThreshold!
  //  - Also test river allin_threshold_pct_stack = 67 where "80" on pot 200 (after B50/C) -> 160 + 50 = 210,
  //    or at X/B200/C/D* (pot 500, stack 200) -> 80% = 400 >= 200, and at "-" with edit 1 "280c" -> 280 > 268 -> A400!
  json s = json::parse(
      R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
      R"("players":[{"id":"BB","role":"OOP","stack":400},{"id":"BTN","role":"IP","stack":400}],)"
      R"("start":{"street":"turn","board":"QsJh2h8d","pot":100},)"
      R"("ranges":{"BB":"AA,KK,KQs,JTs","BTN":"QQ,JJ,AKs,98s"},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
      R"("turn":[{"seat":"BB","bet":"50, 50c, 45","raise":"3x"},{"seat":"BTN","bet":"50","raise":"2.8x, 45, e"}],)"
      R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
      R"("add_allin_spr":0,"force_allin_spr":0,"merging":0.15,"allin_threshold_pct_stack":67,)"
      R"("raise_cap":[2,1,1],"cap_mode":"limit",)"
      R"("edits":[{"op":"add_size","at":"-","size":"75"},)"
      R"({"op":"replace_sizes","at":"X","bet":"280c","scope":"node"}]}})");
  const std::string spot_str = s.dump();

  const auto desc = gs::api::describe_tree(spot_str, "-", -1);
  CHECK(desc.status.ok());
  const auto* root = find_outline_node(desc.outline, "-");
  CHECK(root != nullptr);
  CHECK_EQ(root->actions.size(), size_t(3));  // X, B50, B75
  CHECK_EQ(root->action_provenance.size(), size_t(3));
  CHECK(root->action_provenance[0].sources.empty());  // X
  // B50: two direct expressions ("50", "50c") + one merged expression ("45") with merging_threshold 0.15!
  const auto& b50 = root->action_provenance[1];
  CHECK_NEAR(b50.merging_threshold, 0.15, 1e-12);
  CHECK_EQ(b50.sources.size(), size_t(3));
  CHECK(b50.sources[0].kind == gs::api::SizeSourceKind::kConfigBet && b50.sources[0].street == gs::api::Street::kTurn &&
        b50.sources[0].seat == 0 && b50.sources[0].expr == "50" && !b50.sources[0].merged &&
        b50.sources[0].original_amount == 50 && b50.sources[0].edit_index == -1);
  CHECK(b50.sources[1].expr == "50c" && !b50.sources[1].merged && b50.sources[1].original_amount == 50);
  CHECK(b50.sources[2].expr == "45" && b50.sources[2].merged && b50.sources[2].original_amount == 45);
  // B75: E8-added line (edit 0, expr "75")!
  const auto& b75 = root->action_provenance[2];
  CHECK_EQ(b75.sources.size(), size_t(1));
  CHECK(b75.sources[0].kind == gs::api::SizeSourceKind::kEditAddSize && b75.sources[0].expr == "75" &&
        b75.sources[0].edit_index == 0 && b75.sources[0].original_amount == 75);

  // B50 -> IP facing B50: R162 from "e" + merged "2.8x", "45"!
  const auto* b50_node = find_outline_node(desc.outline, "B50");
  CHECK(b50_node != nullptr && b50_node->actions.size() == 3 && b50_node->actions[2].token == "R162");
  const auto& r162 = b50_node->action_provenance[2];
  CHECK_NEAR(r162.merging_threshold, 0.15, 1e-12);
  CHECK_EQ(r162.sources.size(), size_t(3));
  CHECK(r162.sources[0].kind == gs::api::SizeSourceKind::kConfigRaise && r162.sources[0].seat == 1 &&
        r162.sources[0].expr == "e" && !r162.sources[0].merged);
  CHECK(r162.sources[1].expr == "2.8x" && r162.sources[1].merged && r162.sources[1].original_amount == 140);
  CHECK(r162.sources[2].expr == "45" && r162.sources[2].merged && r162.sources[2].original_amount == 140);

  // X -> IP replaced sizes with "280c" (edit 1), promoted to A400 by allin_threshold_pct_stack (67% of 400 = 268)!
  const auto* x_node = find_outline_node(desc.outline, "X");
  CHECK(x_node != nullptr && x_node->actions.size() == 2 && x_node->actions[1].token == "A400");
  const auto& a400 = x_node->action_provenance[1];
  CHECK_EQ(a400.sources.size(), size_t(2));
  CHECK(a400.sources[0].kind == gs::api::SizeSourceKind::kEditReplaceSizes && a400.sources[0].expr == "280c" &&
        a400.sources[0].edit_index == 1 && a400.sources[0].original_amount == 280);
  CHECK(a400.sources[1].kind == gs::api::SizeSourceKind::kAllInThreshold && a400.sources[1].expr.empty());

  // Round-trip through build -> live outline -> Standard & Full save -> open (default & browse-only) -> Save As ->
  // Full continue -> outline: every single node's action_provenance matches describe_tree identically!
  const std::string f_std = tmp_file("e8b_std.isol");
  const std::string f_full = tmp_file("e8b_full.isol");
  const std::string f_saveas = tmp_file("e8b_saveas.isol");
  const std::string f_legacy = tmp_file("e8b_legacy.isol");

  auto check_outline_matches = [&](const gs::api::TreeOutline& got) {
    CHECK(got.status.ok() && got.nodes.size() == desc.outline.nodes.size());
    for (size_t i = 0; i < got.nodes.size() && i < desc.outline.nodes.size(); ++i) {
      CHECK_EQ(got.nodes[i].action_provenance.size(), desc.outline.nodes[i].action_provenance.size());
      for (size_t a = 0; a < got.nodes[i].action_provenance.size(); ++a)
        CHECK(eq_prov(got.nodes[i].action_provenance[a], desc.outline.nodes[i].action_provenance[a]));
    }
  };

  gs::api::Status st;
  {
    JobRef job(gs::api::job_create("hu_postflop", st));
    CHECK(st.ok() && bool(job));
    CHECK(job->build(spot_str, cpu_opts(true, 2)).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kReady).state == gs::api::JobState::kReady);
    gs::api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 4;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kFinished).state == gs::api::JobState::kFinished);
    SolRef live(job->solution());
    CHECK(bool(live));
    check_outline_matches(live->outline("-", -1));
    CHECK(job->save(f_std, gs::api::SaveMode::kStandard).status.ok());
    CHECK(job->save(f_full, gs::api::SaveMode::kFull).status.ok());
  }

  for (const std::string& f : {f_std, f_full}) {
    for (int32_t mode : {gs::api::kLoadDefault, gs::api::kLoadBrowseOnly}) {
      SolRef loaded(gs::api::solution_open(f, mode, st));
      CHECK(st.ok() && bool(loaded));
      if (loaded) check_outline_matches(loaded->outline("-", -1));
    }
  }
  // Save As preserves tree_provenance.
  {
    SolRef loaded(gs::api::solution_open(f_full, gs::api::kLoadDefault, st));
    CHECK(bool(loaded) && loaded->save(f_saveas, gs::api::SaveMode::kStandard).status.ok());
    SolRef reopened(gs::api::solution_open(f_saveas, gs::api::kLoadBrowseOnly, st));
    CHECK(bool(reopened));
    if (reopened) check_outline_matches(reopened->outline("-", -1));
  }
  // Full continue via build_from_file preserves entered expression text ("50", "45", "2.8x", "e") too!
  {
    JobRef job(gs::api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(f_full, cpu_opts(true, 2)).ok());
    CHECK(wait_state(*job.p, gs::api::JobState::kReady).state == gs::api::JobState::kReady);
    SolRef resumed(job->solution());
    CHECK(bool(resumed));
    if (resumed) check_outline_matches(resumed->outline("-", -1));
  }

  // Older file without `tree_provenance` optional section -> action_provenance is empty ("unknown").
  {
    const gs::spot::HuSpot hs = gs::spot::compile(spot_str);
    const gs::ActionTree tree(hs.tree);
    gs::CpuSolverOptions co;
    co.use_isomorphism = true;
    co.num_threads = 2;
    gs::CpuSolver solver(tree, hs.board, hs.hands, co);
    solver.iterate(4);
    gs::solfile::StandardInput in;
    in.solver = &solver;
    in.isomorphism = true;
    in.spot_json = gs::api::check_spot(spot_str).normalized_json;
    in.solution_id = "0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2d";
    CHECK(gs::solfile::save_standard(f_legacy, in).status.ok());

    SolRef legacy(gs::api::solution_open(f_legacy, gs::api::kLoadBrowseOnly, st));
    CHECK(st.ok() && bool(legacy));
    if (legacy) {
      const auto lo = legacy->outline("-", -1);
      CHECK(lo.status.ok() && lo.nodes.size() == desc.outline.nodes.size());
      for (const auto& n : lo.nodes) CHECK(n.action_provenance.empty());  // absent = unknown
    }
  }

  for (const auto& f : {f_std, f_full, f_saveas, f_legacy}) std::remove(f.c_str());
}
