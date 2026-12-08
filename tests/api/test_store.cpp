// E7b: gs::api::Store over the SQLite library index (contract C11, gui_contracts.md §4.6): scan / rescan from
// folders (corrupt files tolerated and remembered), the index as a cache (deleted or corrupt -> rebuilt, tags
// back from tags.json), the search grammar, tags, files outside the root, remove. MC0b: suit-isomorphic spots
// keep their own rows, files of an older version are scan issues, an index of another version is rebuilt.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <sqlite3.h>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gsol/json.hpp"
#include "store/search.hpp"

using namespace gs;
namespace fs = std::filesystem;
namespace sj = gs::solfile::json;

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

std::string unique_suffix() {
#ifdef _WIN32
  const long long pid = static_cast<long long>(_getpid());
#else
  const long long pid = static_cast<long long>(getpid());
#endif
  const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
  return "_" + std::to_string(pid) + "_" + std::to_string(ts);
}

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
using StoreRef = Ref<api::Store, gs_api_store_release>;

const char* kRiver =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
    R"("seats":[{"id":"BB","stack":200,"range":"QQ,JJ,AQs,KQs,T9s,76s,A2s"},{"id":"BTN","stack":200,"range":"AA,KK,AJs,QJs,A5s,T8s"}],)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},)"
    R"({"seat":"BTN","bet":"50","raise":""}]}}})";
const char* kTurn =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"turn","board":"Ks7d2c5h","pot":60},)"
    R"("seats":[{"id":"SB","stack":150,"range":"AA,KK,AK,KQs,77,22,A5s"},{"id":"BB","stack":150,"range":"QQ,JJ,KJs,K7s,76s,54s,A2s"}],)"
    R"("tree":{"kind":"sizes","sizes":{"turn":[{"seat":"SB","bet":"50","raise":""},{"seat":"BB","bet":"50","raise":""}],)"
    R"("river":[{"seat":"SB","bet":"75","raise":""},{"seat":"BB","bet":"75","raise":""}]}}})";

std::string solve(const std::string& spot, const std::string& file, api::SaveMode mode, uint32_t iterations) {
  api::Status st;
  api::Job* j = api::job_create("hu_postflop", st);
  api::EngineOptions o;
  o.threads = 2;
  o.engine_json = R"({"backend":"cpu"})";
  j->build(spot, o);
  for (int i = 0; i < 20000 && j->progress(0).state != api::JobState::kReady; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  j->go(t);
  for (int i = 0; i < 60000 && j->progress(0).state != api::JobState::kFinished; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const api::SaveResult r = j->save(file, mode);
  gs_api_job_release(j);
  CHECK(r.status.ok());
  return r.solution_id;
}

sj::Value list(api::Store& s, const std::string& query) { return sj::parse(s.list_json(query)); }
size_t total(api::Store& s, const std::string& text) {
  const sj::Value v = list(s, R"({"schema":"gs.store.query/1","text":)" + sj::quote(text) + "}");
  if (v["status"]["code"].as_string() != "ok") return size_t(-1);
  return size_t(v["total"].as_int());
}
std::string read(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

}  // namespace

TEST(api_store_search_grammar) {
  std::vector<store::Token> t;
  CHECK(store::parse_search("board:K72 tag:SRP explo<0.5 explo<=1 mode:full is:missing spot:1:ab engine:hu_postflop qsjh", t).ok());
  CHECK_EQ(t.size(), size_t(9));
  CHECK(t[0].kind == store::Token::kBoardRanks && t[0].ranks.size() == 3);
  CHECK(t[1].kind == store::Token::kTag && t[1].value == "srp");
  CHECK(t[2].kind == store::Token::kExploLt && t[2].number == 0.5);
  CHECK(t[3].kind == store::Token::kExploLe);
  CHECK(t[8].kind == store::Token::kWord);
  t.clear();
  CHECK(store::parse_search("board:Ks7d2c", t).ok() && t[0].kind == store::Token::kBoardCards && t[0].cards.size() == 3);
  for (const char* bad : {"foo:bar", "board:K7x", "mode:huge", "explo<abc", "is:big", "tag:"}) {
    t.clear();
    const api::Status st = store::parse_search(std::string("ok ") + bad, t);
    CHECK(st.code == api::Code::kInvalidArgument);
    CHECK(st.location == bad);
  }
  store::Query q;
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1","limit":0})", q).location == "limit");
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1","bogus":1})", q).location == "bogus");
  CHECK(store::parse_query(R"({"schema":"gs.store.query/2"})", q).location == "schema");
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1","text":"board:QJ2 tag:srp explo<0.5","include":["spot"]})", q).ok());
  CHECK(q.include_spot && !q.include_nodes && q.tokens.size() == 3);
  // Matching on a record.
  store::Record r;
  r.board = "QsJh2h";
  r.title = "BB vs BTN \xC2\xB7 QsJh2h \xC2\xB7 100bb";
  r.tags = {"SRP"};
  r.exploitability_pct = 0.4;
  r.files = {{"/lib/Solutions/my spot.isol", std::string("Solutions/my spot.isol"), 10, 0, false}};
  auto m = [&](const std::string& text) {
    store::Query x;
    x.tokens.clear();
    CHECK(store::parse_search(text, x.tokens).ok());
    return store::matches(x, r);
  };
  CHECK(m("board:QJ2") && m("board:2JQ") && m("board:QsJh2h") && m("board:Qs") && !m("board:QJ3") && !m("board:QhJs2h"));
  CHECK(m("tag:srp") && m("explo<0.5") && !m("explo<0.4") && m("explo<=0.4") && m("btn") && m("MY") && !m("is:missing"));
}

TEST(api_store_scan_list_tags_rebuild) {
  const std::string suf = unique_suffix();
  const fs::path root = fs::temp_directory_path() / ("gpusolver_e7b_library" + suf);
  fs::remove_all(root);
  fs::create_directories(root / "Solutions" / "SRP");
  fs::create_directories(root / "Trees");
  const std::string a = (root / "Solutions" / "river.isol").string();
  const std::string b = (root / "Solutions" / "SRP" / "turn full.isol").string();
  const std::string id_a = solve(kRiver, a, api::SaveMode::kStandard, 20);
  const std::string id_b = solve(kTurn, b, api::SaveMode::kFull, 6);
  // Broken files: garbage, a truncated solution, a spot document that is not JSON; a valid spot document.
  std::ofstream(root / "Solutions" / "garbage.isol") << "GSSOL but not really";
  {
    const std::string bytes = read(a);
    std::ofstream(root / "Solutions" / "truncated.isol", std::ios::binary) << bytes.substr(0, bytes.size() / 2);
  }
  std::ofstream(root / "Trees" / "broken.ispot") << "{ not json";
  std::ofstream(root / "Trees" / "river spot.ispot") << kRiver;
  std::ofstream(root / "notes.txt") << "ignored";

  api::Status st;
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) return;
    CHECK(fs::exists(root / ".index" / "index.sqlite"));
    api::StoreScan sc = s->scan("");
    CHECK(sc.status.ok());
    CHECK_EQ(sc.added, 3);   // two solutions, one document
    CHECK_EQ(sc.failed, 3);  // garbage, truncated, broken.ispot
    CHECK_EQ(int(sc.issues.size()), 3);
    for (const api::ScanIssue& i : sc.issues) CHECK(i.status.code == api::Code::kFormat);
    CHECK_EQ(sc.solution_ids.size(), size_t(2));
    // Unchanged files (broken ones included) are not read again.
    sc = s->scan("");
    CHECK(sc.status.ok());
    CHECK_EQ(sc.added + sc.updated + sc.failed, 0);
    CHECK_EQ(sc.unchanged, 6);
    CHECK(s->rescan().ok());

    // list / get.
    sj::Value all = list(*s.p, R"({"schema":"gs.store.query/1","include":["nodes"]})");
    CHECK(all["status"]["code"].as_string() == "ok");
    if (all["status"]["code"].as_string() != "ok") std::fprintf(stderr, "    list: %s\n", s->list_json(R"({"schema":"gs.store.query/1","include":["nodes"]})").c_str());
    CHECK_EQ(all["total"].as_int(), 2);
    const sj::Value* ra = nullptr;
    for (const sj::Value& r : all["records"].as_array())
      if (r["solution_id"].as_string() == id_a) ra = &r;
    CHECK(ra != nullptr);
    if (ra) {
      CHECK((*ra)["title"].as_string() == "BB vs BTN \xC2\xB7 QsJh2h8d3c \xC2\xB7 100bb");
      CHECK((*ra)["board"].as_string() == "QsJh2h8d3c" && (*ra)["street"].as_string() == "river");
      CHECK((*ra)["save_mode"].as_string() == "standard" && (*ra)["engine"].as_string() == "hu_postflop");
      CHECK((*ra)["iterations"].as_int() == 20);
      CHECK((*ra)["seats"].as_array().size() == 2 && (*ra)["seats"].as_array()[0]["id"].as_string() == "BB");
      CHECK((*ra)["seats"].as_array()[0].find("ev") != nullptr);
      CHECK((*ra)["files"].as_array().at(0)["relative"].as_string() == "Solutions/river.isol");
      CHECK(!(*ra)["missing"].as_bool());
      // nodes: the summary/nodes rows (root included) of the save.
      bool root_row = false;
      for (const sj::Value& n : (*ra)["nodes"].as_array()) root_row = root_row || n["path"].as_string() == "-";
      CHECK(root_row);
      CHECK((*ra)["nodes"].as_array().size() >= 2);
    }
    const sj::Value g = sj::parse(s->get_json(id_b));
    CHECK(g["status"]["code"].as_string() == "ok" && g["total"].as_int() == 1);
    CHECK(g["records"].as_array().at(0)["save_mode"].as_string() == "full");
    CHECK(g["records"].as_array().at(0).find("spot") != nullptr && g["records"].as_array().at(0).find("provenance") != nullptr);
    CHECK(sj::parse(s->get_json("0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b"))["status"]["code"].as_string() == "not_found");

    // Search grammar on the index.
    CHECK_EQ(total(*s.p, "board:QJ2"), size_t(1));
    CHECK_EQ(total(*s.p, "board:K72"), size_t(1));
    CHECK_EQ(total(*s.p, "board:Ks7d2c"), size_t(1));
    CHECK_EQ(total(*s.p, "board:Kh7d2c"), size_t(0));
    CHECK_EQ(total(*s.p, "mode:full"), size_t(1));
    CHECK_EQ(total(*s.p, "engine:hu_postflop"), size_t(2));
    CHECK_EQ(total(*s.p, "explo<1000"), size_t(2));
    CHECK_EQ(total(*s.p, "sb"), size_t(1));       // title "SB vs BB ..."
    CHECK_EQ(total(*s.p, "TURN"), size_t(1));     // file name "turn full.isol"
    CHECK_EQ(total(*s.p, "is:missing"), size_t(0));
    const sj::Value bad = list(*s.p, R"({"schema":"gs.store.query/1","text":"board:QJ2 wat:1"})");
    CHECK(bad["status"]["code"].as_string() == "invalid_argument" && bad["status"]["location"].as_string() == "wat:1");
    CHECK_EQ(list(*s.p, R"({"schema":"gs.store.query/1","folder":"Solutions/SRP"})")["total"].as_int(), 1);
    const sj::Value page = list(*s.p, R"({"schema":"gs.store.query/1","order_by":"title","descending":false,"limit":1,"offset":1})");
    CHECK(page["total"].as_int() == 2 && page["records"].as_array().size() == 1);
    CHECK(page["records"].as_array()[0]["solution_id"].as_string() == id_b);  // "SB vs BB" after "BB vs BTN"

    // Tags: tags.json is the truth; the index copies it.
    CHECK(s->set_tags(id_a, {" srp ", "SRP", "river"}).ok());
    CHECK(s->set_tags(id_b, {"srp"}).ok());
    CHECK(s->set_tags("0193a1c0-0001-7abc-9def-000000000002", {"later"}).ok());  // no solution yet: kept
    CHECK(s->set_tags(id_a, {"a,b"}).code == api::Code::kInvalidArgument);
    const sj::Value tf = sj::parse(read(root / "tags.json"));
    CHECK(tf["schema"].as_string() == "gs.tags/1");
    CHECK(tf["tags"][id_a].as_array().size() == 2);
    const sj::Value tj = sj::parse(s->tags_json());
    CHECK(tj["status"]["code"].as_string() == "ok");
    CHECK(tj["tags"].as_array().size() == 3);
    CHECK(tj["tags"].as_array()[0]["tag"].as_string() == "srp" && tj["tags"].as_array()[0]["count"].as_int() == 2);
    CHECK_EQ(total(*s.p, "tag:SRP"), size_t(2));
    CHECK_EQ(total(*s.p, "tag:river"), size_t(1));
    // GS_STORE_DUMP_DIR=<dir>: writes the Store's answers there, for tools/schemas/validate.py-style checks.
    if (const char* dir = std::getenv("GS_STORE_DUMP_DIR")) {
      const std::pair<const char*, std::string> docs[] = {
          {"list_all.json", s->list_json(R"({"schema":"gs.store.query/1","include":["spot","provenance","nodes"]})")},
          {"get.json", s->get_json(id_b)},
          {"tags_answer.json", s->tags_json()},
          {"tags_file.json", read(root / "tags.json")},
          {"bad_query.json", s->list_json(R"({"schema":"gs.store.query/1","text":"wat:1"})")},
          {"not_found.json", s->get_json("0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b")}};
      for (const auto& [name, text] : docs) std::ofstream(fs::path(dir) / name) << text;
    }
  }
  // The index is a cache: delete it, the next rescan rebuilds the same rows (tags from tags.json) ...
  fs::remove_all(root / ".index");
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    CHECK_EQ(total(*s.p, ""), size_t(0));
    const api::StoreScan sc = s->scan("");
    CHECK_EQ(sc.added, 3);
    CHECK_EQ(total(*s.p, ""), size_t(2));
    CHECK_EQ(total(*s.p, "tag:srp"), size_t(2));
  }
  // ... and a corrupt index file is replaced.
  { std::ofstream(root / ".index" / "index.sqlite", std::ios::binary | std::ios::trunc) << "this is not a database at all, really"; }
  for (const char* sfx : {"-wal", "-shm"}) fs::remove(root.string() + "/.index/index.sqlite" + sfx);
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) return;
    CHECK(s->rescan().ok());
    CHECK_EQ(total(*s.p, ""), size_t(2));

    // A file that went away inside the root is dropped by the rescan; a repaired file is indexed.
    fs::remove(a);
    fs::copy_file(b, root / "Solutions" / "garbage.isol", fs::copy_options::overwrite_existing);  // same SolutionID
    api::StoreScan sc = s->scan("");
    CHECK(sc.status.ok());
    CHECK_EQ(sc.removed, 1);
    CHECK_EQ(sc.updated + sc.added, 1);
    CHECK_EQ(total(*s.p, ""), size_t(1));
    const sj::Value g = sj::parse(s->get_json(id_b));
    CHECK(g["records"].as_array().at(0)["files"].as_array().size() == 2);  // one SolutionID, two files

    // A file outside the root: added explicitly, flagged missing when it goes, kept.
    const fs::path outside = fs::temp_directory_path() / ("gpusolver_e7b_outside" + suf + ".isol");
    const std::string id_o = solve(kRiver, outside.string(), api::SaveMode::kStandard, 5);
    CHECK(s->add_file(outside.string()).ok());
    sj::Value go = sj::parse(s->get_json(id_o));
    CHECK(go["records"].as_array().at(0)["files"].as_array().at(0).find("relative") == nullptr);
    fs::remove(outside);
    CHECK(s->rescan().ok());
    go = sj::parse(s->get_json(id_o));
    CHECK(go["status"]["code"].as_string() == "ok");
    CHECK(go["records"].as_array().at(0)["missing"].as_bool());
    CHECK_EQ(total(*s.p, "is:missing"), size_t(1));
    CHECK_EQ(list(*s.p, R"({"schema":"gs.store.query/1","include_missing":false})")["total"].as_int(), 1);
    CHECK(s->add_file(outside.string()).code == api::Code::kNotFound);
    CHECK(s->add_file((root / "notes.txt").string()).code == api::Code::kInvalidArgument);
    // add_file of a corrupt file reports it.
    std::ofstream(root / "Solutions" / "bad2.isol") << "junk";
    CHECK(s->add_file((root / "Solutions" / "bad2.isol").string()).code == api::Code::kFormat);

    // remove: forget (tags stay in tags.json), or delete the files too.
    CHECK(s->remove(id_o, false).ok());
    CHECK(sj::parse(s->get_json(id_o))["status"]["code"].as_string() == "not_found");
    CHECK(s->remove(id_b, true).ok());
    CHECK(!fs::exists(b) && !fs::exists(root / "Solutions" / "garbage.isol"));
    CHECK_EQ(total(*s.p, ""), size_t(0));
    CHECK(s->remove(id_b, false).code == api::Code::kNotFound);
    CHECK(sj::parse(read(root / "tags.json"))["tags"].find(id_b) != nullptr);
  }
  fs::remove_all(root);
}

// MC0b: spot key version 3 is suit-canonical, so two suit-isomorphic spots share a key; each solution keeps
// its own board and spot (spots rows are keyed by the exact spot). gs.sol/1 and gs.spot/1 files are scan
// issues that say "older version", and an index of another version (user_version, meta.spot_key_v) is
// rebuilt once.
TEST(api_store_isomorphic_spots_and_old_files) {
  const fs::path root = fs::temp_directory_path() / ("gpusolver_mc0b_library" + unique_suffix());
  fs::remove_all(root);
  fs::create_directories(root / "Solutions");
  fs::create_directories(root / "Trees");
  // kRiver with spades and hearts swapped (the ranges have no suit-specific tokens).
  std::string iso = kRiver;
  const size_t at = iso.find("QsJh2h8d3c");
  CHECK(at != std::string::npos);
  iso.replace(at, 10, "QhJs2s8d3c");
  const std::string a = (root / "Solutions" / "A.isol").string();
  const std::string b = (root / "Solutions" / "B.isol").string();
  const std::string id_a = solve(kRiver, a, api::SaveMode::kStandard, 5);
  const std::string id_b = solve(iso, b, api::SaveMode::kStandard, 5);
  {
    std::string old = read(a);  // a gs.sol/1 file: the version word after "GSSOL\0"
    old[6] = 1;
    std::ofstream(root / "Solutions" / "old.isol", std::ios::binary) << old;
  }
  std::ofstream(root / "Trees" / "old.ispot") << R"({"schema":"gs.spot/1","players":[]})";
  std::ofstream(root / "Trees" / "old doc.ispot") << R"({"schema":"gs.spotdoc/1","spot":{}})";
  std::ofstream(root / "Trees" / "new.ispot") << kRiver;

  api::Status st;
  std::string key;
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) return;
    const api::StoreScan sc = s->scan("");
    CHECK(sc.status.ok());
    CHECK_EQ(sc.added, 3);  // A, B, new.ispot
    CHECK_EQ(sc.failed, 3);
    int old_files = 0;
    for (const api::ScanIssue& i : sc.issues) {
      CHECK(i.status.code == api::Code::kFormat);
      CHECK(i.status.message.find("older version") != std::string::npos);
      if (i.status.message.find("older version") == std::string::npos)
        std::fprintf(stderr, "    %s: %s\n", i.file.c_str(), i.status.message.c_str());
      old_files += i.file.find("old") != std::string::npos ? 1 : 0;
    }
    CHECK_EQ(old_files, 3);

    const sj::Value ga = sj::parse(s->get_json(id_a)), gb = sj::parse(s->get_json(id_b));
    CHECK(ga["status"]["code"].as_string() == "ok" && gb["status"]["code"].as_string() == "ok");
    if (ga["status"]["code"].as_string() != "ok" || gb["status"]["code"].as_string() != "ok") return;
    const sj::Value& ra = ga["records"].as_array().at(0);
    const sj::Value& rb = gb["records"].as_array().at(0);
    key = ra["spot_key"].as_string();
    CHECK(key == rb["spot_key"].as_string());  // one group
    CHECK(ra["board"].as_string() == "QsJh2h8d3c" && rb["board"].as_string() == "QhJs2s8d3c");
    CHECK(ra["title"].as_string().find("QsJh2h8d3c") != std::string::npos);
    CHECK(rb["title"].as_string().find("QhJs2s8d3c") != std::string::npos);
    CHECK(ra["spot"]["start"]["board"].as_string() == "QsJh2h8d3c");
    CHECK(rb["spot"]["start"]["board"].as_string() == "QhJs2s8d3c");
    CHECK_EQ(total(*s.p, "board:QsJh2h8d3c"), size_t(1));
    CHECK_EQ(total(*s.p, "board:QhJs2s8d3c"), size_t(1));
    CHECK_EQ(total(*s.p, "board:QJ832"), size_t(2));
    CHECK_EQ(total(*s.p, "spot:" + key), size_t(2));
    // Removing one keeps the other's spot row.
    CHECK(s->remove(id_a, false).ok());
    const sj::Value gb2 = sj::parse(s->get_json(id_b));
    CHECK(gb2["status"]["code"].as_string() == "ok");
    if (gb2["status"]["code"].as_string() == "ok")
      CHECK(gb2["records"].as_array().at(0)["board"].as_string() == "QhJs2s8d3c");
    CHECK_EQ(total(*s.p, ""), size_t(1));
  }
  // An index whose rows use another spot key version, or of another index version, is rebuilt on open.
  const std::string index = (root / ".index" / "index.sqlite").string();
  for (const char* sql : {"UPDATE meta SET value = '1' WHERE key = 'spot_key_v'", "PRAGMA user_version = 1"}) {
    {
      sqlite3* db = nullptr;
      CHECK(sqlite3_open(index.c_str(), &db) == SQLITE_OK);
      CHECK(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
      sqlite3_close(db);
    }
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) return;
    CHECK_EQ(total(*s.p, ""), size_t(0));  // rebuilt: empty until the scan
    const api::StoreScan sc = s->scan("");
    CHECK_EQ(sc.added, 3);  // A, B (forgotten above, found again), new.ispot
    CHECK_EQ(sc.failed, 3);
    CHECK_EQ(total(*s.p, "spot:" + key), size_t(2));
  }
  {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(index.c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* q = nullptr;
    CHECK(sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key = 'spot_key_v'", -1, &q, nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(q) == SQLITE_ROW &&
          std::string(reinterpret_cast<const char*>(sqlite3_column_text(q, 0))) == "3");
    sqlite3_finalize(q);
    sqlite3_close(db);
  }
  fs::remove_all(root);
}

// A folder the walk cannot list is an issue, and the rows below it stay: a transient I/O error never makes a
// scan forget files it did not reach (C11: the index forgets only files that have gone).
TEST(api_store_unlistable_folder_keeps_rows) {
#ifndef _WIN32
  const fs::path root = fs::temp_directory_path() / ("gpusolver_e7b_library_perm" + unique_suffix());
  fs::remove_all(root);
  fs::create_directories(root / "Solutions" / "Locked");
  const std::string a = (root / "Solutions" / "river.isol").string();
  const std::string b = (root / "Solutions" / "Locked" / "turn.isol").string();
  const std::string id_a = solve(kRiver, a, api::SaveMode::kStandard, 5);
  const std::string id_b = solve(kTurn, b, api::SaveMode::kStandard, 3);
  api::Status st;
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) return;
    api::StoreScan sc = s->scan("");
    CHECK(sc.status.ok() && sc.added == 2 && sc.failed == 0);
    const fs::path locked = root / "Solutions" / "Locked";
    fs::permissions(locked, fs::perms::none);
    std::error_code ec;
    fs::directory_iterator probe(locked, ec);
    if (!ec) {  // root (e.g. in a container) lists it anyway: nothing to test
      std::fprintf(stderr, "    skipped: permissions do not apply to this user\n");
    } else {
      for (const std::string& target : {std::string(), (root / "Solutions").string()}) {
        sc = s->scan(target);
        CHECK(sc.status.ok());  // the scan as a whole ran
        CHECK_EQ(sc.failed, 1);
        CHECK_EQ(sc.removed, 0);
        CHECK(sc.issues.size() == 1 && sc.issues[0].status.code == api::Code::kIo);
        CHECK(sc.issues.size() == 1 && sc.issues[0].file == locked.lexically_normal().generic_string());
        CHECK(sj::parse(s->get_json(id_b))["status"]["code"].as_string() == "ok");
        CHECK_EQ(total(*s.p, ""), size_t(2));
      }
      // A file that did go, outside the locked folder, is still forgotten.
      fs::remove(a);
      sc = s->scan("");
      CHECK_EQ(sc.removed, 1);
      CHECK(sj::parse(s->get_json(id_a))["status"]["code"].as_string() == "not_found");
      CHECK(sj::parse(s->get_json(id_b))["status"]["code"].as_string() == "ok");
    }
    fs::permissions(locked, fs::perms::owner_all);
    sc = s->scan("");
    CHECK(sc.status.ok() && sc.failed == 0);
  }
  fs::remove_all(root);
#endif
}
