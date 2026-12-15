#include "store/library.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "gpusolver/hand_indexer.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "session/job_state.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"
#include "store/search.hpp"

namespace gs::store {

namespace {

#include "store/index_sql.inc"  // kIndexSql: schemas/gs.index.v1.sql

namespace fs = std::filesystem;
namespace json = solfile::json;

constexpr int kIndexVersion = 3;  // 3: TR2 family_key column on spots; 2: spots keyed by spot_id; 1: by spot_key
constexpr const char* kIndexSchema = "gs.index/1";
constexpr const char* kWriter = "gpusolver E7b";

// ---- Time and paths ------------------------------------------------------------------------------------
std::string rfc3339(int64_t ns_since_epoch) {
  using namespace std::chrono;
  const sys_seconds t{seconds(ns_since_epoch >= 0 ? ns_since_epoch / 1000000000 : (ns_since_epoch - 999999999) / 1000000000)};
  const sys_days d = floor<days>(t);
  const year_month_day ymd{d};
  const hh_mm_ss<seconds> hms{t - d};
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", int(ymd.year()), unsigned(ymd.month()),
                unsigned(ymd.day()), int(hms.hours().count()), int(hms.minutes().count()), int(hms.seconds().count()));
  return buf;
}
int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}
int64_t mtime_ns(const fs::path& p) {
  const auto ft = fs::last_write_time(p);
  // file_clock offers either to_sys (libc++, libstdc++) or to_utc (the MSVC STL, also under clang-cl); clock_cast
  // works with both, but libc++ before 19 lacks it.
#if defined(_MSC_VER) || defined(_WIN32)
  const auto st = std::chrono::clock_cast<std::chrono::system_clock>(ft);
#else
  const auto st = std::chrono::file_clock::to_sys(ft);
#endif
  return std::chrono::duration_cast<std::chrono::nanoseconds>(st.time_since_epoch()).count();
}
std::string normalize(const std::string& p) {
  std::string s = fs::absolute(fs::path(p)).lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}
// Path relative to the root when inside it.
std::optional<std::string> relative_to(const std::string& path, const std::string& root) {
  if (path.size() <= root.size() || path.compare(0, root.size(), root) != 0 || path[root.size()] != '/')
    return std::nullopt;
  return path.substr(root.size() + 1);
}
bool under(const std::string& path, const std::string& folder) {
  return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/';
}
std::string ext_lower(const fs::path& p) { return lower(p.extension().string()); }

// ---- SQLite ---------------------------------------------------------------------------------------------
class Stmt {
 public:
  Stmt(sqlite3* db, const char* sql) : db_(db) {
    if (sqlite3_prepare_v2(db, sql, -1, &st_, nullptr) != SQLITE_OK)
      throw StoreError(api::Code::kInternal, std::string("index: ") + sqlite3_errmsg(db));
  }
  ~Stmt() { sqlite3_finalize(st_); }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;
  Stmt& bind(int i, const std::string& s) {
    sqlite3_bind_text(st_, i, s.data(), int(s.size()), SQLITE_TRANSIENT);
    return *this;
  }
  Stmt& bind(int i, const char* s) { return bind(i, std::string(s)); }
  Stmt& bind(int i, int64_t v) {
    sqlite3_bind_int64(st_, i, v);
    return *this;
  }
  Stmt& bind(int i, int v) { return bind(i, int64_t(v)); }
  Stmt& bind(int i, double v) {
    sqlite3_bind_double(st_, i, v);
    return *this;
  }
  Stmt& bind(int i, const std::optional<double>& v) {
    if (v) sqlite3_bind_double(st_, i, *v);
    else sqlite3_bind_null(st_, i);
    return *this;
  }
  Stmt& bind(int i, const std::optional<std::string>& v) {
    if (v) return bind(i, *v);
    sqlite3_bind_null(st_, i);
    return *this;
  }
  bool step() {
    const int rc = sqlite3_step(st_);
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    throw StoreError(api::Code::kIo, std::string("index: ") + sqlite3_errmsg(db_));
  }
  void run() {
    while (step()) {
    }
    sqlite3_reset(st_);
  }
  std::string text(int c) const {
    const unsigned char* p = sqlite3_column_text(st_, c);
    return p ? std::string(reinterpret_cast<const char*>(p), size_t(sqlite3_column_bytes(st_, c))) : std::string();
  }
  bool null(int c) const { return sqlite3_column_type(st_, c) == SQLITE_NULL; }
  int64_t i64(int c) const { return sqlite3_column_int64(st_, c); }
  double dbl(int c) const { return sqlite3_column_double(st_, c); }
  std::optional<double> opt_dbl(int c) const { return null(c) ? std::nullopt : std::optional<double>(dbl(c)); }
  std::optional<std::string> opt_text(int c) const {
    return null(c) ? std::nullopt : std::optional<std::string>(text(c));
  }

 private:
  sqlite3* db_;
  sqlite3_stmt* st_ = nullptr;
};

void exec(sqlite3* db, const char* sql) {
  char* err = nullptr;
  if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
    const std::string m = err ? err : "error";
    sqlite3_free(err);
    throw StoreError(api::Code::kIo, "index: " + m);
  }
}

class Transaction {
 public:
  explicit Transaction(sqlite3* db) : db_(db) { exec(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!done_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void commit() {
    exec(db_, "COMMIT");
    done_ = true;
  }

 private:
  sqlite3* db_;
  bool done_ = false;
};

// ---- JSON helpers ---------------------------------------------------------------------------------------
json::Value status_json(const api::Status& st) {
  json::Value s = json::Value::object();
  s.set("code", json::Value::string(std::string(session::code_name(st.code))));
  s.set("location", json::Value::string(st.location));
  s.set("message", json::Value::string(st.message));
  return s;
}
const json::Value* member(const json::Value& v, const char* k) { return v.is_object() ? v.find(k) : nullptr; }
std::string str_or(const json::Value& v, const char* k, std::string def = {}) {
  const json::Value* m = member(v, k);
  return m && m->is_string() ? m->as_string() : def;
}
std::optional<double> num_opt(const json::Value& v, const char* k) {
  const json::Value* m = member(v, k);
  return m && m->is_number() ? std::optional<double>(m->as_number()) : std::nullopt;
}
std::optional<double> arr_num(const json::Value& v, const char* k, size_t i) {
  const json::Value* m = member(v, k);
  if (!m || !m->is_array() || i >= m->as_array().size() || !m->as_array()[i].is_number()) return std::nullopt;
  return m->as_array()[i].as_number();
}
std::string number_text(double d) { return json::canonical_number(d); }
std::string format_count(uint64_t n) {
  const std::string s = std::to_string(n);
  std::string out;
  out.reserve(s.size() + s.size() / 3);
  for (size_t i = 0; i < s.size(); ++i) {
    if (i > 0 && (s.size() - i) % 3 == 0) out += ',';
    out += s[i];
  }
  return out;
}
json::Value arr_or_empty(const json::Value& v, const char* k) {
  const json::Value* m = member(v, k);
  return m && m->is_array() ? *m : json::Value::array();
}

// ---- Reading files --------------------------------------------------------------------------------------
std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) throw StoreError(api::Code::kIo, "cannot open " + p.generic_string());
  std::ostringstream o;
  o << f.rdbuf();
  if (!f.good() && !f.eof()) throw StoreError(api::Code::kIo, "cannot read " + p.generic_string());
  return o.str();
}

// Root node facts from the first tree record (gsol_format.md §4.1), read without the rest of the section.
struct RootNode {
  int kind = 0, actor = -1;
  int64_t pot = 0;
};
RootNode read_root_node(const solfile::FileInfo& fi) {
  const solfile::SectionRef* t = fi.find("tree");
  if (!t || t->length < 4 + solfile::kTreeRecordBytes) throw solfile::FormatError("gs.sol: tree section too short");
  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw StoreError(api::Code::kIo, "cannot open " + fi.path);
  unsigned char b[4 + solfile::kTreeRecordBytes];
  f.seekg(std::streamoff(fi.data_start + t->offset));
  f.read(reinterpret_cast<char*>(b), sizeof b);
  if (!f) throw solfile::FormatError("gs.sol: truncated tree section");
  RootNode r;
  r.kind = b[4 + 4];
  const int actor = b[4 + 6];
  r.actor = r.kind == 0 ? actor : -1;
  int32_t pot;
  std::memcpy(&pot, b + 4 + 24, 4);
  r.pot = pot;
  return r;
}

RootNode read_root_node_mw(const solfile::FileInfo& fi, int64_t pot) {
  const solfile::SectionRef* t = fi.find("tree/mw");
  if (!t || t->length < 28) throw solfile::FormatError("gs.sol: tree/mw section too short");
  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw StoreError(api::Code::kIo, "cannot open " + fi.path);
  unsigned char b[28];
  f.seekg(std::streamoff(fi.data_start + t->offset));
  f.read(reinterpret_cast<char*>(b), sizeof b);
  if (!f) throw solfile::FormatError("gs.sol: truncated tree/mw section");
  RootNode r;
  r.kind = b[4];
  const int actor = b[6];
  r.actor = r.kind == 0 ? actor : -1;
  r.pot = pot;
  return r;
}

RootNode read_root_node_v2(const solfile::FileInfo& fi) {
  const solfile::SectionRef* t = fi.find("tree/v2");
  if (!t || t->length < 12 + 20) throw solfile::FormatError("gs.sol: tree/v2 section too short");
  std::ifstream f(fi.path, std::ios::binary);
  if (!f) throw StoreError(api::Code::kIo, "cannot open " + fi.path);
  unsigned char b[12 + 20];
  f.seekg(std::streamoff(fi.data_start + t->offset));
  f.read(reinterpret_cast<char*>(b), sizeof b);
  if (!f) throw solfile::FormatError("gs.sol: truncated tree/v2 section");
  RootNode r;
  r.kind = b[12 + 4];
  const int actor = b[12 + 6];
  r.actor = r.kind == 0 ? actor : -1;
  int32_t pot = 0;
  std::memcpy(&pot, b + 12 + 16, 4);
  r.pot = pot;
  return r;
}

solfile::FileInfo read_store_solution_info(const std::string& path) {
  solfile::FileInfo fi = solfile::read_container(path, [](const std::string&) { return true; });
  std::string game;
  try {
    game = fi.header["game"].as_string("game");
    const int64_t seats = fi.header["seats"].as_int("seats");
    if (game == solfile::kGameHuPostflop) {
      if (seats != 2) throw solfile::FormatError("gs.sol: a hu_postflop solution has 2 seats");
    } else if (game == "mw3_postflop") {
      if (seats != 3) throw solfile::FormatError("gs.sol: a mw3_postflop solution has 3 seats");
    } else if (game == "nlhe_preflop" || game == "nlhe_blueprint") {
      if (seats < 2 || seats > 10) throw solfile::FormatError("gs.sol: a " + game + " solution has 2 to 10 seats");
    } else if (game == "nlhe_postflop3") {
      if (seats != 3) throw solfile::FormatError("gs.sol: an nlhe_postflop3 solution has 3 seats");
    } else {
      throw solfile::FormatError(
          "gs.sol: a \"" + game + "\" solution is not a supported NLHE solution" +
          (game == "hu_postflop_omaha" ? std::string(" (the hu_postflop_omaha engine opens it)")
                                       : std::string(": it needs an engine this version does not have")));
    }
  } catch (const std::invalid_argument& e) {
    throw solfile::FormatError(std::string("gs.sol: bad header: ") + e.what());
  }
  const bool mw3 = game == "mw3_postflop";
  const bool preflop = game == "nlhe_preflop";
  const bool blueprint = game == "nlhe_blueprint";
  const bool flop3 = game == "nlhe_postflop3";
  auto is_bucket_strat = [](const std::string& n) {
    return n == "strategy/flop/buckets" || n == "strategy/turn/buckets" || n == "strategy/river/buckets";
  };
  auto known_req = [&](const std::string& n) {
    if (preflop) return n == "tree/v2" || n == "strategy/preflop" || n == "summary/root";
    if (blueprint) return n == "tree/v2" || n == "strategy/preflop" || n == "summary/root" || is_bucket_strat(n);
    if (flop3) return n == "tree/mw" || n == "summary/root" || is_bucket_strat(n);
    return (mw3 ? n == "tree/mw" : n == "tree") || n == "hands" || n == "boards" || n == "strategy/flop" ||
           n == "strategy/turn" || n == "strategy/river" || n == "summary/root";
  };
  for (const solfile::SectionRef& s : fi.sections)
    if (s.required && !known_req(s.name)) throw solfile::FormatError("gs.sol: unknown required section " + s.name);
  std::vector<const char*> req;
  if (preflop) {
    req = {"tree/v2", "strategy/preflop", "summary/root"};
  } else if (blueprint) {
    req = {"tree/v2", "strategy/preflop", "summary/root", "strategy/flop/buckets", "strategy/turn/buckets",
           "strategy/river/buckets"};
  } else if (flop3) {
    req = {"tree/mw", "summary/root", "strategy/flop/buckets", "strategy/turn/buckets", "strategy/river/buckets"};
  } else {
    req = {mw3 ? "tree/mw" : "tree", "hands", "summary/root"};
  }
  for (const char* r : req)
    if (!fi.find(r)) throw solfile::FormatError(std::string("gs.sol: missing required section ") + r);
  return fi;
}

const char* kind_name(int k) {
  switch (k) {
    case 0: return "decision";
    case 1: return "chance";
    case 2: return "terminal_fold";
    default: return "terminal_showdown";
  }
}

std::string read_tags_file_text(const std::string& root) {
  const fs::path p = fs::path(root) / "tags.json";
  std::error_code ec;
  if (!fs::exists(p, ec)) return {};
  return read_file(p);
}

// gs.tags/1 -> id -> tags. Throws StoreError(kFormat) when malformed.
std::map<std::string, std::vector<std::string>> parse_tags_file(const std::string& text) {
  std::map<std::string, std::vector<std::string>> out;
  if (text.empty()) return out;
  json::Value v;
  try {
    v = json::parse(text);
  } catch (const json::ParseError& e) {
    throw StoreError(api::Code::kFormat, std::string("tags.json: ") + e.what());
  }
  if (!v.is_object() || str_or(v, "schema") != "gs.tags/1") throw StoreError(api::Code::kFormat, "tags.json: not gs.tags/1");
  const json::Value* t = member(v, "tags");
  if (!t || !t->is_object()) throw StoreError(api::Code::kFormat, "tags.json: no tags object");
  for (const auto& [id, list] : t->as_object()) {
    if (!list.is_array()) throw StoreError(api::Code::kFormat, "tags.json: tags of " + id + " are not an array");
    auto& dst = out[id];
    for (const json::Value& x : list.as_array())
      if (x.is_string()) dst.push_back(x.as_string());
  }
  return out;
}

// Tag rules (gs.store.v1.json $defs/tag): trimmed, 1..64 characters, no commas; unique ignoring case.
api::Status clean_tags(const api::StringVec& in, std::vector<std::string>& out) {
  std::set<std::string> seen;
  for (const std::string& raw : in) {
    size_t a = 0, b = raw.size();
    while (a < b && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
    const std::string t = raw.substr(a, b - a);
    if (t.empty() || t.size() > 64 || t.find(',') != std::string::npos)
      return {api::Code::kInvalidArgument, "a tag is 1 to 64 characters without commas: \"" + raw + "\"", raw};
    if (seen.insert(lower(t)).second) out.push_back(t);
  }
  return {};
}

void write_atomic(const fs::path& p, const std::string& bytes) {
  const fs::path tmp = p.string() + ".tmp";
  {
    std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
    if (!o) throw StoreError(api::Code::kIo, "cannot write " + tmp.generic_string());
    o.write(bytes.data(), std::streamsize(bytes.size()));
    o.flush();
    if (!o) throw StoreError(api::Code::kIo, "write failed: " + tmp.generic_string());
  }
  std::error_code ec;
  fs::rename(tmp, p, ec);
  if (ec) {
    fs::remove(tmp, ec);
    throw StoreError(api::Code::kIo, "cannot rename " + tmp.generic_string());
  }
}

}  // namespace

// =========================================================================================================
struct Library::Impl {
  std::string root, index_path;
  sqlite3* db = nullptr;
  std::mutex mu;

  ~Impl() { close(); }
  void close() {
    if (db) sqlite3_close_v2(db);
    db = nullptr;
  }

  void open() {
    std::error_code ec;
    fs::create_directories(fs::path(root) / ".index", ec);
    if (ec) throw StoreError(api::Code::kIo, "cannot create " + root + "/.index: " + ec.message());
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (attempt == 1) {  // another version, or not a database: the index is a cache, rebuild it
        close();
        for (const char* suffix : {"", "-wal", "-shm"}) fs::remove(index_path + suffix, ec);
      }
      if (sqlite3_open_v2(index_path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                          nullptr) != SQLITE_OK) {
        if (attempt == 0) continue;
        const std::string m = db ? sqlite3_errmsg(db) : "cannot open";
        close();
        throw StoreError(api::Code::kIo, "index " + index_path + ": " + m);
      }
      try {
        sqlite3_busy_timeout(db, 5000);
        exec(db, "PRAGMA busy_timeout = 5000");
        exec(db, "PRAGMA journal_mode = WAL");
        exec(db, "PRAGMA foreign_keys = ON");
        int64_t version = 0, tables = 0;
        {
          Stmt s(db, "PRAGMA user_version");
          if (s.step()) version = s.i64(0);
        }
        {
          Stmt s(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table'");
          if (s.step()) tables = s.i64(0);
        }
        if (version == 0 && tables == 0) {
          create();
          return;
        }
        if (version == kIndexVersion) {
          Stmt s(db, "SELECT value FROM meta WHERE key = 'schema'");
          // Rows keyed with another spot key version (gs.spot/1's 1 or 2 before MC0b) are rebuilt once.
          Stmt k(db, "SELECT value FROM meta WHERE key = 'spot_key_v'");
          if (s.step() && s.text(0) == kIndexSchema && k.step() &&
              k.text(0) == std::to_string(spot::kSpotKeyVersion))
            return;
        }
      } catch (const StoreError&) {
        if (attempt == 1) throw;
        continue;  // e.g. "file is not a database"
      }
    }
    throw StoreError(api::Code::kIo, "index " + index_path + ": cannot be rebuilt");
  }

  void create() {
    Transaction tx(db);
    exec(db, kIndexSql);
    Stmt m(db, "INSERT INTO meta (key, value) VALUES (?, ?)");
    const std::pair<const char*, std::string> rows[] = {{"schema", kIndexSchema},
                                                        {"spot_key_v", std::to_string(spot::kSpotKeyVersion)},
                                                        {"library_root", root},
                                                        {"built_at", rfc3339(now_ns())},
                                                        {"writer", kWriter}};
    for (const auto& [k, v] : rows) m.bind(1, k).bind(2, v).run();
    tx.commit();
  }

  // ---- Scanning -----------------------------------------------------------------------------------------
  struct Seen {
    std::set<std::string> files, documents, errors;
    std::vector<std::string> partial;  // folders the walk could not list in full: sweep keeps their rows
    bool kept(const std::string& p) const {
      for (const std::string& d : partial)
        if (under(p, d)) return true;
      return false;
    }
  };

  void drop_orphans() {
    exec(db, "DELETE FROM solutions WHERE solution_id NOT IN (SELECT solution_id FROM files)");
    exec(db, "DELETE FROM spots WHERE spot_id NOT IN (SELECT spot_id FROM solutions)");
  }

  void record_error(const std::string& path, int64_t bytes, int64_t mtime, const api::Status& st, api::StoreScan& r) {
    Stmt(db, "DELETE FROM files WHERE path = ?").bind(1, path).run();
    Stmt(db, "DELETE FROM documents WHERE path = ?").bind(1, path).run();
    Stmt(db,
         "INSERT INTO scan_errors (path, bytes, mtime_ns, code, message, indexed_at) VALUES (?, ?, ?, ?, ?, ?) "
         "ON CONFLICT(path) DO UPDATE SET bytes = excluded.bytes, mtime_ns = excluded.mtime_ns, code = excluded.code, "
         "message = excluded.message, indexed_at = excluded.indexed_at")
        .bind(1, path)
        .bind(2, bytes)
        .bind(3, mtime)
        .bind(4, std::string(session::code_name(st.code)))
        .bind(5, st.message)
        .bind(6, rfc3339(now_ns()))
        .run();
    r.issues.push_back({path, st});
    ++r.failed;
  }

  bool unchanged(const char* table, const std::string& path, int64_t bytes, int64_t mtime) {
    std::string sql = std::string("SELECT bytes, mtime_ns") + (std::string(table) == "files" ? ", missing" : "") +
                      " FROM " + table + " WHERE path = ?";
    Stmt s(db, sql.c_str());
    s.bind(1, path);
    if (!s.step()) return false;
    if (std::string(table) == "files" && s.i64(2) != 0) return false;
    return s.i64(0) == bytes && s.i64(1) == mtime;
  }

  // Indexes one file found on disk; returns false when it is not a library file (wrong extension / place).
  bool index_one(const fs::path& p, api::StoreScan& r, Seen& seen) {
    const std::string path = normalize(p.string());
    const std::string ext = ext_lower(p);
    const bool isol = ext == ".isol";
    const bool ispot = ext == ".ispot" && under(path, root + "/Trees");
    if (!isol && !ispot) return false;
    std::error_code ec;
    const int64_t bytes = int64_t(fs::file_size(p, ec));
    if (ec) {
      record_error(path, 0, 0, {api::Code::kIo, "cannot read " + path + ": " + ec.message(), ""}, r);
      seen.errors.insert(path);
      return true;
    }
    int64_t mtime = 0;
    try {
      mtime = mtime_ns(p);
    } catch (const std::exception&) {
    }
    (isol ? seen.files : seen.documents).insert(path);
    if (unchanged(isol ? "files" : "documents", path, bytes, mtime)) {
      ++r.unchanged;
      return true;
    }
    if (unchanged("scan_errors", path, bytes, mtime)) {  // an unchanged broken file is not read again
      seen.errors.insert(path);
      ++r.unchanged;
      return true;
    }
    bool existed;
    {
      Stmt s(db, isol ? "SELECT 1 FROM files WHERE path = ?" : "SELECT 1 FROM documents WHERE path = ?");
      existed = s.bind(1, path).step();
    }
    api::Status st;
    std::string id;
    try {
      Transaction tx(db);
      if (isol) id = index_solution(path, bytes, mtime);
      else index_document(path, bytes, mtime);
      Stmt(db, "DELETE FROM scan_errors WHERE path = ?").bind(1, path).run();
      tx.commit();
    } catch (const solfile::FormatError& e) {
      st = {api::Code::kFormat, e.what(), ""};
    } catch (const solfile::json::ParseError& e) {
      st = {api::Code::kFormat, e.what(), ""};
    } catch (const StoreError& e) {
      st = {e.code, e.what(), e.location};
    } catch (const std::invalid_argument& e) {
      st = {api::Code::kFormat, e.what(), ""};
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& e) {  // read_info's I/O errors
      st = {api::Code::kIo, e.what(), ""};
    }
    if (!st.ok()) {
      Transaction tx(db);
      record_error(path, bytes, mtime, st, r);
      drop_orphans();
      tx.commit();
      (isol ? seen.files : seen.documents).erase(path);
      seen.errors.insert(path);
      return true;
    }
    if (existed) ++r.updated;
    else ++r.added;
    if (isol) r.solution_ids.push_back(id);
    return true;
  }

  // One .isol: header + summary sections (never the strategy or state sections). Inside a transaction.
  std::string index_solution(const std::string& path, int64_t bytes, int64_t mtime) {
    const solfile::FileInfo fi = read_store_solution_info(path);
    const json::Value& h = fi.header;
    const std::string id = str_or(h, "solution_id");
    if (id.empty()) throw solfile::FormatError("gs.sol: header has no solution_id");
    std::string mode = str_or(h, "save_mode", "standard");
    const json::Value* spot = member(h, "spot");
    if (!spot || !spot->is_object()) throw solfile::FormatError("gs.sol: header has no spot");
    const std::string spot_json = json::canonical(*spot);
    // Exact identity of the spot: suit-isomorphic spots share the spot key (version 3 is suit-canonical) but
    // keep their own row, board and spot.
    const std::string spot_id = spot::sha256_hex(spot_json);
    std::string spot_key = str_or(h, "spot_key");
    if (spot_key.empty()) spot_key = spot::spot_key(spot_json).spot_key;
    const size_t colon = spot_key.find(':');
    const int64_t key_v = colon == std::string::npos ? 0 : std::strtoll(spot_key.substr(0, colon).c_str(), nullptr, 10);
    // TR2: board-free family key computed from the file's normalized spot_json BEFORE board stripping.
    api::Status fk_st;
    std::string family_key = spot::spot_family_key(spot_json, fk_st);
    if (!fk_st.ok()) family_key.clear();

    // Spot facts.
    const json::Value& game = (*spot)["game"];
    const json::Value& start = (*spot)["start"];
    const std::string street = str_or(start, "street");
    const std::string board = str_or(start, "board");
    std::vector<int> ranks = board_ranks(board);
    std::sort(ranks.rbegin(), ranks.rend());
    std::string branks;
    for (int r : ranks) branks += r >= 0 ? "23456789TJQKA"[r] : '?';
    // gs.spot/2 seats, in postflop action order: heads-up seat 0 is OOP, seat 1 IP (spot_v2.md §3).
    std::vector<SeatRow> seats;
    double eff = -1;
    std::string seat_ids;
    if (const json::Value* pl = member(*spot, "seats"); pl && pl->is_array()) {
      const size_t n = pl->as_array().size();
      int i = 0;
      for (const json::Value& p : pl->as_array()) {
        SeatRow s;
        s.index = i;
        s.id = str_or(p, "id");
        if (street != "preflop") {
          if (n == 2) s.role = i == 0 ? "OOP" : "IP";
          else if (n == 3) s.role = i == 0 ? "OOP" : i == 1 ? "MID" : "IP";
        }
        ++i;
        const double stack = num_opt(p, "stack").value_or(0);
        eff = eff < 0 ? stack : std::min(eff, stack);
        seat_ids += (seat_ids.empty() ? "" : ",") + s.id;
        seats.push_back(std::move(s));
      }
    }
    if (eff < 0) eff = 0;
    const double bb = num_opt(game, "bb").value_or(1);
    const double pot = num_opt(start, "pot").value_or(0);
    const double rake = member(game, "rake") ? num_opt(game["rake"], "pct").value_or(0) : 0;
    std::string title;
    for (size_t i = 0; i < seats.size(); ++i) title += (i ? " vs " : "") + seats[i].id;
    if (!board.empty()) {
      title += " \xC2\xB7 " + board;
    } else if (!street.empty()) {
      title += " \xC2\xB7 " + std::string(1, char(std::toupper(static_cast<unsigned char>(street[0])))) + street.substr(1);
    }
    title += " \xC2\xB7 " + number_text(bb > 0 ? eff / bb : eff) + "bb";

    // Provenance and summary/root.
    const json::Value& prov = h["provenance"];
    json::Value summary = json::Value::object();
    if (const solfile::SectionRef* s = fi.find("summary/root")) summary = json::parse(solfile::read_section(fi, *s));
    for (size_t i = 0; i < seats.size(); ++i) {
      seats[i].ev = arr_num(summary, "ev", i);
      seats[i].equity = arr_num(summary, "equity", i);
      seats[i].mes = arr_num(summary, "mes", i);
    }
    std::optional<double> expl_pct = num_opt(summary, "exploitability_pct"),
                          expl_chips = num_opt(summary, "exploitability_chips");
    if (const json::Value* sm = member(summary, "metrics"); sm && sm->is_object()) {
      if (!expl_pct) expl_pct = num_opt(*sm, "exploitability_pct");
      if (!expl_chips) expl_chips = num_opt(*sm, "exploitability_chips");
    }
    json::Value header_wo_spot = json::Value::object();
    for (const auto& [k, v] : h.as_object())
      if (k != "spot") header_wo_spot.set(k, v);
    const json::Value& tree = h["tree"];
    const bool iso = member(h, "layout") && member(h["layout"], "isomorphism") && h["layout"]["isomorphism"].is_bool() &&
                     h["layout"]["isomorphism"].as_bool();
    std::optional<double> wall = num_opt(prov, "wall_s");

    // Previous solution of this path (a save over an existing file), to drop it if it loses its last file.
    Stmt(db,
         "INSERT INTO spots (spot_id, spot_key, spot_key_v, variant, street, board, board_ranks, pot, eff_stack, bb, "
         "seat_ids, rake_pct, family_key, spot_json) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
         "ON CONFLICT(spot_id) DO UPDATE SET spot_key = excluded.spot_key, spot_key_v = excluded.spot_key_v, "
         "family_key = excluded.family_key")
        .bind(1, spot_id)
        .bind(2, spot_key)
        .bind(3, key_v)
        .bind(4, str_or(game, "variant", "nlhe"))
        .bind(5, street)
        .bind(6, board)
        .bind(7, branks)
        .bind(8, pot)
        .bind(9, eff)
        .bind(10, bb)
        .bind(11, seat_ids)
        .bind(12, rake)
        .bind(13, family_key)
        .bind(14, spot_json)
        .run();
    const std::string parent = str_or(prov, "parent_solution_id");
    Stmt(db,
         "INSERT INTO solutions (solution_id, spot_id, parent_id, save_mode, engine, engine_version, backend, created, "
         "iterations, wall_s, primary_metric, primary_value, exploitability_pct, exploitability_chips, isomorphism, "
         "tree_fingerprint, tree_nodes, title, header_json) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
         "?, ?) ON CONFLICT(solution_id) DO UPDATE SET spot_id = excluded.spot_id, parent_id = excluded.parent_id, "
         "save_mode = excluded.save_mode, engine = excluded.engine, engine_version = excluded.engine_version, backend = "
         "excluded.backend, created = excluded.created, iterations = excluded.iterations, wall_s = excluded.wall_s, "
         "primary_metric = excluded.primary_metric, primary_value = excluded.primary_value, exploitability_pct = "
         "excluded.exploitability_pct, exploitability_chips = excluded.exploitability_chips, isomorphism = "
         "excluded.isomorphism, tree_fingerprint = excluded.tree_fingerprint, tree_nodes = excluded.tree_nodes, title = "
         "excluded.title, header_json = excluded.header_json")
        .bind(1, id)
        .bind(2, spot_id)
        .bind(3, parent.empty() ? std::optional<std::string>() : std::optional<std::string>(parent))
        .bind(4, mode)
        .bind(5, str_or(prov, "engine", "hu_postflop"))
        .bind(6, str_or(prov, "version"))
        .bind(7, str_or(prov, "backend"))
        .bind(8, str_or(prov, "created"))
        .bind(9, int64_t(num_opt(prov, "iterations").value_or(num_opt(summary, "iteration").value_or(0))))
        .bind(10, wall)
        .bind(11, expl_pct ? std::optional<std::string>("exploitability_pct") : std::nullopt)
        .bind(12, expl_pct)
        .bind(13, expl_pct)
        .bind(14, expl_chips)
        .bind(15, int64_t(iso ? 1 : 0))
        .bind(16, str_or(tree, "fingerprint"))
        .bind(17, int64_t(num_opt(tree, "nodes").value_or(0)))
        .bind(18, title)
        .bind(19, json::canonical(header_wo_spot))
        .run();
    Stmt(db, "DELETE FROM solution_seats WHERE solution_id = ?").bind(1, id).run();
    {
      Stmt ins(db, "INSERT INTO solution_seats (solution_id, seat, seat_id, role, ev, equity, mes) VALUES (?, ?, ?, ?, ?, ?, ?)");
      for (const SeatRow& s : seats)
        ins.bind(1, id).bind(2, int64_t(s.index)).bind(3, s.id).bind(4, s.role).bind(5, s.ev).bind(6, s.equity).bind(7, s.mes).run();
    }
    // Node summaries: the root from summary/root (unless summary/nodes has it), then summary/nodes and
    // summary/turns.
    Stmt(db, "DELETE FROM nodes WHERE solution_id = ?").bind(1, id).run();
    Stmt ins(db,
             "INSERT OR REPLACE INTO nodes (solution_id, path, source, street, kind, actor, pot, line_freq, actions, "
             "action_freq, action_ev, seat_ev, seat_equity, seat_eqr) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    std::set<std::string> paths;
    std::vector<std::pair<std::string, json::Value>> summaries;
    for (const char* name : {"summary/nodes", "summary/turns"}) {
      const solfile::SectionRef* s = fi.find(name);
      if (!s || s->codec != "json") continue;
      const json::Value v = json::parse(solfile::read_section(fi, *s));
      const json::Value* nodes = member(v, "nodes");
      if (!nodes || !nodes->is_array()) continue;
      for (const json::Value& n : nodes->as_array()) {
        if (!n.is_object() || str_or(n, "path").empty()) continue;
        paths.insert(str_or(n, "path"));
        summaries.emplace_back(name, n);
      }
    }
    if (!paths.count("-")) {
      const double chip_unit = num_opt(game, "chip_unit").value_or(1.0);
      const int64_t engine_pot = int64_t(std::llround(chip_unit > 0.0 ? pot / chip_unit : pot));
      const RootNode rn = fi.find("tree")      ? read_root_node(fi)
                        : fi.find("tree/v2")   ? read_root_node_v2(fi)
                                               : read_root_node_mw(fi, engine_pot);
      json::Value seat_ev = arr_or_empty(summary, "ev"), seat_eq = arr_or_empty(summary, "equity");
      ins.bind(1, id).bind(2, "-").bind(3, "summary/root").bind(4, street).bind(5, kind_name(rn.kind));
      ins.bind(6, int64_t(rn.actor)).bind(7, rn.pot).bind(8, std::optional<double>()).bind(9, "[]").bind(10, "[]");
      ins.bind(11, "[]").bind(12, json::canonical(seat_ev)).bind(13, json::canonical(seat_eq)).bind(14, "[]").run();
    }
    for (const auto& [src, n] : summaries) {
      ins.bind(1, id).bind(2, str_or(n, "path")).bind(3, src).bind(4, str_or(n, "street")).bind(5, str_or(n, "kind", "decision"));
      ins.bind(6, int64_t(num_opt(n, "actor").value_or(-1))).bind(7, int64_t(num_opt(n, "pot").value_or(0)));
      ins.bind(8, num_opt(n, "line_freq"));
      int c = 9;
      for (const char* k : {"actions", "action_freq", "action_ev", "seat_ev", "seat_equity", "seat_eqr"})
        ins.bind(c++, json::canonical(arr_or_empty(n, k)));
      ins.run();
    }
    // The file row; a save over a file of another solution moves the path to this one.
    Stmt(db,
         "INSERT INTO files (path, relative, solution_id, bytes, mtime_ns, missing, indexed_at) VALUES (?, ?, ?, ?, ?, 0, "
         "?) ON CONFLICT(path) DO UPDATE SET relative = excluded.relative, solution_id = excluded.solution_id, bytes = "
         "excluded.bytes, mtime_ns = excluded.mtime_ns, missing = 0, indexed_at = excluded.indexed_at")
        .bind(1, path)
        .bind(2, relative_to(path, root))
        .bind(3, id)
        .bind(4, bytes)
        .bind(5, mtime)
        .bind(6, rfc3339(now_ns()))
        .run();
    drop_orphans();
    return id;
  }

  void index_document(const std::string& path, int64_t bytes, int64_t mtime) {
    const std::string text = read_file(path);
    const json::Value doc = json::parse(text);  // not JSON: a scan issue
    std::optional<std::string> key;
    bool legacy = false;
    try {
      const json::Value* spot = doc.is_object() && str_or(doc, "schema") == "gs.spotdoc/2" ? member(doc, "spot") : &doc;
      if (spot && spot->is_object()) {
        spot::CheckResult r = spot::check(json::canonical(*spot));
        if (r.preflop_rooted) r = spot::check_preflop(json::canonical(*spot));  // MC6: keyed like check_spot
        else if (r.multiway && !r.legacy) r = spot::check_multiway(json::canonical(*spot));
        legacy = r.legacy;
        if (!r.first_error() && !r.spot_key.empty()) key = r.spot_key;
      }
    } catch (const std::exception&) {  // a spot that does not check: no key
    }
    // A gs.spot/1 or gs.spotdoc/1 is a scan issue like a gs.sol/1 solution ("made by an older version"), not
    // a document without a key: the app cannot open it either.
    if (legacy) throw solfile::FormatError(spot::kLegacySpotMessage);
    Stmt(db,
         "INSERT INTO documents (path, relative, spot_key, title, bytes, mtime_ns, indexed_at) VALUES (?, ?, ?, ?, ?, ?, "
         "?) ON CONFLICT(path) DO UPDATE SET relative = excluded.relative, spot_key = excluded.spot_key, title = "
         "excluded.title, bytes = excluded.bytes, mtime_ns = excluded.mtime_ns, indexed_at = excluded.indexed_at")
        .bind(1, path)
        .bind(2, relative_to(path, root))
        .bind(3, key)
        .bind(4, fs::path(path).stem().string())
        .bind(5, bytes)
        .bind(6, mtime)
        .bind(7, rfc3339(now_ns()))
        .run();
  }

  // Rows of files under `folder` that the walk did not see: dropped inside the root, flagged missing outside.
  void sweep(const std::string& folder, const Seen& seen, api::StoreScan& r) {
    Transaction tx(db);
    std::vector<std::string> gone;
    {
      Stmt s(db, "SELECT path FROM files");
      while (s.step()) {
        const std::string p = s.text(0);
        if (under(p, folder) && !seen.files.count(p) && !seen.kept(p)) gone.push_back(p);
      }
    }
    for (const std::string& p : gone) {
      if (relative_to(p, root)) Stmt(db, "DELETE FROM files WHERE path = ?").bind(1, p).run();
      else Stmt(db, "UPDATE files SET missing = 1 WHERE path = ?").bind(1, p).run();
      ++r.removed;
    }
    for (const char* table : {"documents", "scan_errors"}) {
      std::vector<std::string> g;
      {
        Stmt s(db, (std::string("SELECT path FROM ") + table).c_str());
        while (s.step()) {
          const std::string p = s.text(0);
          const bool kept = std::string(table) == "documents" ? seen.documents.count(p) > 0 : seen.errors.count(p) > 0;
          if (under(p, folder) && !kept && !seen.kept(p)) g.push_back(p);
        }
      }
      for (const std::string& p : g) {
        Stmt(db, (std::string("DELETE FROM ") + table + " WHERE path = ?").c_str()).bind(1, p).run();
        if (std::string(table) == "documents") ++r.removed;
      }
    }
    drop_orphans();
    tx.commit();
  }

  // Root scan: files outside the root are kept and flagged by existence; tags.json replaces the tags table.
  void refresh_outside_and_tags(api::StoreScan& r) {
    std::vector<std::pair<std::string, bool>> outside;
    {
      Stmt s(db, "SELECT path, missing FROM files WHERE relative IS NULL");
      while (s.step()) outside.emplace_back(s.text(0), s.i64(1) != 0);
    }
    std::map<std::string, std::vector<std::string>> tags;
    bool tags_ok = true;
    try {
      tags = parse_tags_file(read_tags_file_text(root));
    } catch (const StoreError& e) {
      tags_ok = false;
      r.issues.push_back({root + "/tags.json", {e.code, e.what(), ""}});
      ++r.failed;
    }
    Transaction tx(db);
    for (const auto& [p, was_missing] : outside) {
      std::error_code ec;
      const bool missing = !fs::is_regular_file(p, ec);
      if (missing != was_missing) Stmt(db, "UPDATE files SET missing = ? WHERE path = ?").bind(1, int64_t(missing)).bind(2, p).run();
    }
    if (tags_ok) {
      exec(db, "DELETE FROM tags");
      Stmt ins(db, "INSERT OR IGNORE INTO tags (solution_id, tag) VALUES (?, ?)");
      for (const auto& [id, list] : tags)
        for (const std::string& t : list) ins.bind(1, id).bind(2, t).run();
    }
    tx.commit();
  }

  // Indexes the files below `dir` (not following directory links, skipping .index folders). A folder that cannot
  // be listed, or whose listing stops on an error, is an issue and goes into seen.partial, so a transient I/O
  // error never makes sweep() forget files the walk did not reach.
  void walk(const fs::path& dir, api::StoreScan& r, Seen& seen) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec), end;
    auto fail = [&] {
      const std::string d = normalize(dir.string());
      r.issues.push_back({d, {api::Code::kIo, "cannot list " + d + ": " + ec.message(), ""}});
      ++r.failed;
      seen.partial.push_back(d);
    };
    if (ec) return fail();
    std::vector<fs::path> subdirs;
    while (it != end) {
      const fs::directory_entry& e = *it;
      std::error_code eec;
      if (e.is_directory(eec) && !e.is_symlink(eec)) {
        if (e.path().filename() != ".index") subdirs.push_back(e.path());
      } else if (e.is_regular_file(eec)) {
        index_one(e.path(), r, seen);
      }
      it.increment(ec);
      if (ec) return fail();
    }
    for (const fs::path& d : subdirs) walk(d, r, seen);
  }

  api::StoreScan scan(const std::string& arg) {
    api::StoreScan r;
    const bool whole = arg.empty();
    const std::string target = whole ? root : normalize(arg);
    std::error_code ec;
    Seen seen;
    if (fs::is_directory(target, ec)) {
      {
        fs::directory_iterator probe(target, ec);
        if (ec) {
          r.status = {api::Code::kIo, "cannot list " + target + ": " + ec.message(), ""};
          return r;
        }
      }
      walk(target, r, seen);
      sweep(target, seen, r);
      if (whole) refresh_outside_and_tags(r);
    } else if (fs::is_regular_file(target, ec)) {
      const size_t failed = r.issues.size();
      if (!index_one(target, r, seen)) {
        r.status = {api::Code::kInvalidArgument,
                    "not a library file (a .isol, or a .ispot under " + root + "/Trees): " + target, target};
        return r;
      }
      if (r.issues.size() > failed) r.status = r.issues.back().status;  // a single file's failure is the scan's
    } else {
      // Gone: forget it (inside the root) or flag it missing (outside), then report.
      Transaction tx(db);
      if (relative_to(target, root)) Stmt(db, "DELETE FROM files WHERE path = ?").bind(1, target).run();
      else Stmt(db, "UPDATE files SET missing = 1 WHERE path = ?").bind(1, target).run();
      r.removed = sqlite3_changes(db) > 0 ? 1 : 0;
      Stmt(db, "DELETE FROM documents WHERE path = ?").bind(1, target).run();
      drop_orphans();
      tx.commit();
      r.status = {api::Code::kNotFound, "no such file or folder: " + target, target};
    }
    return r;
  }

  // ---- Records ------------------------------------------------------------------------------------------
  std::vector<Record> load_records(const std::optional<std::string>& only) {
    std::vector<Record> out;
    std::unordered_map<std::string, size_t> at;
    {
      std::string sql =
          "SELECT s.solution_id, p.spot_key, s.parent_id, s.title, s.save_mode, s.engine, s.engine_version, s.backend, "
          "s.created, s.iterations, s.wall_s, s.primary_metric, s.primary_value, s.exploitability_pct, s.isomorphism, "
          "p.variant, p.board, p.street, p.pot, p.eff_stack, p.bb, p.rake_pct, p.spot_json, s.header_json, p.family_key "
          "FROM solutions s JOIN spots p ON p.spot_id = s.spot_id";
      if (only) sql += " WHERE s.solution_id = ?";
      Stmt s(db, sql.c_str());
      if (only) s.bind(1, *only);
      while (s.step()) {
        Record r;
        r.solution_id = s.text(0);
        r.spot_key = s.text(1);
        r.parent_id = s.text(2);
        r.title = s.text(3);
        r.save_mode = s.text(4);
        r.engine = s.text(5);
        r.engine_version = s.text(6);
        r.backend = s.text(7);
        r.created = s.text(8);
        r.iterations = s.i64(9);
        r.wall_s = s.opt_dbl(10);
        r.primary_metric = s.text(11);
        r.primary_value = s.opt_dbl(12);
        r.exploitability_pct = s.opt_dbl(13);
        r.isomorphism = s.i64(14) != 0;
        r.variant = s.text(15);
        r.board = s.text(16);
        r.street = s.text(17);
        r.pot = s.dbl(18);
        r.eff_stack = s.dbl(19);
        r.bb = s.dbl(20);
        r.rake_pct = s.dbl(21);
        r.spot_json = s.text(22);
        r.header_json = s.text(23);
        r.family_key = s.text(24);
        at[r.solution_id] = out.size();
        out.push_back(std::move(r));
      }
    }
    {
      Stmt s(db, "SELECT solution_id, path, relative, bytes, mtime_ns, missing FROM files ORDER BY missing, path");
      while (s.step())
        if (auto i = at.find(s.text(0)); i != at.end())
          out[i->second].files.push_back({s.text(1), s.opt_text(2), s.i64(3), s.i64(4), s.i64(5) != 0});
    }
    {
      Stmt s(db, "SELECT solution_id, seat, seat_id, role, ev, equity, mes FROM solution_seats ORDER BY solution_id, seat");
      while (s.step())
        if (auto i = at.find(s.text(0)); i != at.end())
          out[i->second].seats.push_back({int(s.i64(1)), s.text(2), s.text(3), s.opt_dbl(4), s.opt_dbl(5), s.opt_dbl(6)});
    }
    {
      Stmt s(db, "SELECT solution_id, tag FROM tags ORDER BY solution_id, tag COLLATE NOCASE");
      while (s.step())
        if (auto i = at.find(s.text(0)); i != at.end()) out[i->second].tags.push_back(s.text(1));
    }
    return out;
  }

  json::Value nodes_json(const std::string& id) {
    json::Value a = json::Value::array();
    Stmt s(db,
           "SELECT path, source, street, kind, actor, pot, line_freq, actions, action_freq, action_ev, seat_ev, "
           "seat_equity, seat_eqr FROM nodes WHERE solution_id = ? ORDER BY path <> '-', source = 'summary/turns', length(path), path");
    s.bind(1, id);
    while (s.step()) {
      json::Value n = json::Value::object();
      n.set("path", json::Value::string(s.text(0)));
      n.set("source", json::Value::string(s.text(1)));
      n.set("street", json::Value::string(s.text(2)));
      n.set("kind", json::Value::string(s.text(3)));
      n.set("actor", json::Value::number(double(s.i64(4))));
      n.set("pot", json::Value::number(double(s.i64(5))));
      if (!s.null(6)) n.set("line_freq", json::Value::number(s.dbl(6)));
      const char* keys[] = {"actions", "action_freq", "action_ev", "seat_ev", "seat_equity", "seat_eqr"};
      for (int k = 0; k < 6; ++k) {
        json::Value v = json::parse(s.text(7 + k));
        if (v.is_array() && !v.as_array().empty()) n.set(keys[k], v);
      }
      a.mutable_array().push_back(n);
    }
    return a;
  }

  json::Value record_json(const Record& r, bool spot, bool prov, bool nodes) {
    json::Value v = json::Value::object();
    v.set("solution_id", json::Value::string(r.solution_id));
    v.set("spot_key", json::Value::string(r.spot_key));
    v.set("family_key", json::Value::string(r.family_key));
    if (!r.parent_id.empty()) v.set("parent_id", json::Value::string(r.parent_id));
    v.set("title", json::Value::string(r.title));
    v.set("save_mode", json::Value::string(r.save_mode));
    v.set("engine", json::Value::string(r.engine));
    if (!r.engine_version.empty()) v.set("engine_version", json::Value::string(r.engine_version));
    if (!r.backend.empty()) v.set("backend", json::Value::string(r.backend));
    v.set("created", json::Value::string(r.created));
    v.set("iterations", json::Value::number(double(r.iterations)));
    if (r.wall_s) v.set("wall_s", json::Value::number(std::max(0.0, *r.wall_s)));
    json::Value header = json::Value::object();
    try {
      header = json::parse(r.header_json);
    } catch (const json::ParseError&) {
    }
    const json::Value* pv = member(header, "provenance");
    if (pv && pv->is_object()) {
      if (const json::Value* m = member(*pv, "metrics"); m && m->is_object()) v.set("metrics", *m);
    }
    if (!r.primary_metric.empty()) v.set("primary_metric", json::Value::string(r.primary_metric));
    if (r.exploitability_pct) v.set("exploitability_pct", json::Value::number(*r.exploitability_pct));
    v.set("isomorphism", json::Value::boolean(r.isomorphism));
    v.set("variant", json::Value::string(r.variant));
    v.set("board", json::Value::string(r.board));
    v.set("street", json::Value::string(r.street));
    v.set("pot", json::Value::number(r.pot));
    v.set("eff_stack", json::Value::number(r.eff_stack));
    v.set("bb", json::Value::number(r.bb));
    v.set("rake_pct", json::Value::number(r.rake_pct));
    json::Value seats = json::Value::array();
    for (const SeatRow& s : r.seats) {
      json::Value x = json::Value::object();
      x.set("index", json::Value::number(s.index));
      x.set("id", json::Value::string(s.id));
      if (!s.role.empty()) x.set("role", json::Value::string(s.role));
      if (s.ev) x.set("ev", json::Value::number(*s.ev));
      if (s.equity) x.set("equity", json::Value::number(*s.equity));
      if (s.mes) x.set("mes", json::Value::number(*s.mes));
      seats.mutable_array().push_back(x);
    }
    v.set("seats", seats);
    json::Value tags = json::Value::array();
    for (const std::string& t : r.tags) tags.mutable_array().push_back(json::Value::string(t));
    v.set("tags", tags);
    json::Value files = json::Value::array();
    for (const FileRow& f : r.files) {
      json::Value x = json::Value::object();
      x.set("path", json::Value::string(f.path));
      if (f.relative) x.set("relative", json::Value::string(*f.relative));
      x.set("bytes", json::Value::number(double(f.bytes)));
      x.set("mtime", json::Value::string(rfc3339(f.mtime_ns)));
      x.set("missing", json::Value::boolean(f.missing));
      files.mutable_array().push_back(x);
    }
    v.set("files", files);
    v.set("missing", json::Value::boolean(r.missing()));
    if (spot) v.set("spot", json::parse(r.spot_json));
    if (prov) v.set("provenance", pv && pv->is_object() ? *pv : json::Value::object());
    if (nodes) v.set("nodes", nodes_json(r.solution_id));
    return v;
  }

  std::string list(const Query& q) {
    std::vector<Record> all = load_records(q.solution_id);
    std::vector<const Record*> hits;
    for (const Record& r : all)
      if (matches(q, r)) hits.push_back(&r);
    order(q, hits);
    json::Value records = json::Value::array();
    for (size_t i = size_t(q.offset); i < hits.size() && records.as_array().size() < size_t(q.limit); ++i)
      records.mutable_array().push_back(record_json(*hits[i], q.include_spot, q.include_provenance, q.include_nodes));
    json::Value v = json::Value::object();
    v.set("schema", json::Value::string("gs.store.list/1"));
    v.set("status", status_json({}));
    v.set("total", json::Value::number(double(hits.size())));
    v.set("offset", json::Value::number(double(q.offset)));
    v.set("records", records);
    return json::canonical(v);
  }

  std::string families_json() {
    constexpr uint64_t kFlopsTotal = 1755;
    constexpr double kNaturalTotal = 22100.0;
    std::vector<Record> all = load_records(std::nullopt);
    struct FamilyGroup {
      std::string family_key;
      std::vector<const Record*> recs;
      std::set<uint64_t> flop_indices;
      uint64_t natural_weight_sum = 0;
    };
    std::map<std::string, FamilyGroup> groups;
    for (const Record& r : all) {
      if (r.street != "flop" || r.family_key.empty() || r.missing()) continue;
      FamilyGroup& g = groups[r.family_key];
      if (g.family_key.empty()) g.family_key = r.family_key;
      g.recs.push_back(&r);
      if (const auto cards = parse_cards(r.board); cards && cards->size() == 3) {
        const CanonicalResult cb = canonicalize_board(*cards, /*ordered_streets=*/false);
        if (g.flop_indices.insert(cb.index).second) {
          g.natural_weight_sum += uint64_t(cb.multiplicity);
        }
      }
    }
    std::vector<FamilyGroup*> ordered;
    ordered.reserve(groups.size());
    for (auto& kv : groups) {
      FamilyGroup& g = kv.second;
      std::sort(g.recs.begin(), g.recs.end(), [](const Record* a, const Record* b) {
        if (a->board != b->board) return a->board < b->board;
        return a->solution_id < b->solution_id;
      });
      ordered.push_back(&g);
    }
    std::sort(ordered.begin(), ordered.end(), [](const FamilyGroup* a, const FamilyGroup* b) {
      if (a->flop_indices.size() != b->flop_indices.size()) return a->flop_indices.size() > b->flop_indices.size();
      if (a->natural_weight_sum != b->natural_weight_sum) return a->natural_weight_sum > b->natural_weight_sum;
      return a->family_key < b->family_key;
    });

    json::Value fam_arr = json::Value::array();
    for (const FamilyGroup* g : ordered) {
      const Record* ref = g->recs.front();
      const uint64_t flops_covered = uint64_t(g->flop_indices.size());
      const double natural_coverage = double(g->natural_weight_sum) / kNaturalTotal;

      std::string name;
      for (size_t i = 0; i < ref->seats.size(); ++i) name += (i ? " vs " : "") + ref->seats[i].id;
      const double stack_bb = ref->bb > 0 ? ref->eff_stack / ref->bb : ref->eff_stack;
      if (!name.empty()) name += " \xC2\xB7 ";
      name += number_text(stack_bb) + "bb (" + format_count(flops_covered) + " of " + format_count(kFlopsTotal) +
              " flops)";

      json::Value sols = json::Value::array();
      for (const Record* r : g->recs) {
        json::Value s = json::Value::object();
        s.set("solution_id", json::Value::string(r->solution_id));
        s.set("spot_key", json::Value::string(r->spot_key));
        s.set("board", json::Value::string(r->board));
        s.set("path", json::Value::string(r->files.empty() ? std::string() : r->files.front().path));
        s.set("engine", json::Value::string(r->engine));
        if (r->exploitability_pct) s.set("exploitability_pct", json::Value::number(*r->exploitability_pct));
        sols.mutable_array().push_back(std::move(s));
      }

      json::Value f = json::Value::object();
      f.set("family_key", json::Value::string(g->family_key));
      f.set("name", json::Value::string(name));
      f.set("flops_covered", json::Value::number(double(flops_covered)));
      f.set("flops_total", json::Value::number(double(kFlopsTotal)));
      f.set("natural_weight_sum", json::Value::number(double(g->natural_weight_sum)));
      f.set("natural_coverage", json::Value::number(natural_coverage));
      f.set("variant", json::Value::string(ref->variant));
      f.set("pot", json::Value::number(ref->pot));
      f.set("eff_stack", json::Value::number(ref->eff_stack));
      f.set("bb", json::Value::number(ref->bb));
      f.set("solutions", std::move(sols));
      fam_arr.mutable_array().push_back(std::move(f));
    }

    json::Value v = json::Value::object();
    v.set("schema", json::Value::string("gs.store.families/1"));
    v.set("status", status_json({}));
    v.set("families", std::move(fam_arr));
    return json::canonical(v);
  }
};

// =========================================================================================================
Library::Library(const std::string& root) : impl_(std::make_unique<Impl>()) {
  if (root.empty()) throw StoreError(api::Code::kInvalidArgument, "no library root");
  impl_->root = normalize(root);
  impl_->index_path = impl_->root + "/.index/index.sqlite";
  impl_->open();
}
Library::~Library() = default;
const std::string& Library::root() const { return impl_->root; }

api::StoreScan Library::scan(const std::string& path) {
  std::lock_guard lk(impl_->mu);
  return impl_->scan(path);
}

std::string Library::list_json(const std::string& query_json) {
  std::lock_guard lk(impl_->mu);
  Query q;
  if (api::Status st = parse_query(query_json, q); !st.ok()) return error_list_json(st);
  return impl_->list(q);
}

std::string Library::get_json(const std::string& id) {
  std::lock_guard lk(impl_->mu);
  Query q;
  q.solution_id = id;
  q.include_spot = q.include_provenance = true;
  q.limit = 1;
  std::string out = impl_->list(q);
  if (out.find("\"total\":0") != std::string::npos)
    return error_list_json({api::Code::kNotFound, "no indexed solution " + id, id});
  return out;
}

api::Status Library::set_tags(const std::string& id, const api::StringVec& in) {
  std::lock_guard lk(impl_->mu);
  if (id.empty()) return {api::Code::kInvalidArgument, "no solution id", ""};
  std::vector<std::string> tags;
  if (api::Status st = clean_tags(in, tags); !st.ok()) return st;
  // tags.json first (the truth), then the index copy.
  auto all = parse_tags_file(read_tags_file_text(impl_->root));
  if (tags.empty()) all.erase(id);
  else all[id] = tags;
  json::Value t = json::Value::object();
  for (const auto& [k, list] : all) {
    json::Value a = json::Value::array();
    for (const std::string& x : list) a.mutable_array().push_back(json::Value::string(x));
    t.set(k, a);
  }
  json::Value doc = json::Value::object();
  doc.set("schema", json::Value::string("gs.tags/1"));
  doc.set("tags", t);
  write_atomic(fs::path(impl_->root) / "tags.json", json::canonical(doc) + "\n");
  Transaction tx(impl_->db);
  Stmt(impl_->db, "DELETE FROM tags WHERE solution_id = ?").bind(1, id).run();
  Stmt ins(impl_->db, "INSERT OR IGNORE INTO tags (solution_id, tag) VALUES (?, ?)");
  for (const std::string& x : tags) ins.bind(1, id).bind(2, x).run();
  tx.commit();
  return {};
}

std::string Library::tags_json() {
  std::lock_guard lk(impl_->mu);
  json::Value tags = json::Value::array();
  Stmt s(impl_->db,
         "SELECT min(t.tag), sum(CASE WHEN s.solution_id IS NULL THEN 0 ELSE 1 END) AS n FROM tags t LEFT JOIN "
         "solutions s ON s.solution_id = t.solution_id GROUP BY t.tag COLLATE NOCASE ORDER BY n DESC, min(t.tag) "
         "COLLATE NOCASE");
  while (s.step()) {
    json::Value x = json::Value::object();
    x.set("tag", json::Value::string(s.text(0)));
    x.set("count", json::Value::number(double(s.i64(1))));
    tags.mutable_array().push_back(x);
  }
  json::Value v = json::Value::object();
  v.set("schema", json::Value::string("gs.store.tags/1"));
  v.set("status", status_json({}));
  v.set("tags", tags);
  return json::canonical(v);
}

std::string Library::families_json() {
  std::lock_guard lk(impl_->mu);
  return impl_->families_json();
}

api::Status Library::remove(const std::string& id, bool delete_file) {
  std::lock_guard lk(impl_->mu);
  std::vector<std::pair<std::string, bool>> files;
  {
    Stmt s(impl_->db, "SELECT 1 FROM solutions WHERE solution_id = ?");
    if (!s.bind(1, id).step()) return {api::Code::kNotFound, "no indexed solution " + id, id};
  }
  {
    Stmt s(impl_->db, "SELECT path, missing FROM files WHERE solution_id = ?");
    s.bind(1, id);
    while (s.step()) files.emplace_back(s.text(0), s.i64(1) != 0);
  }
  api::Status result;
  if (delete_file) {
    for (const auto& [p, missing] : files) {
      std::error_code ec;
      if (!fs::remove(p, ec) && ec) {
        result = {api::Code::kIo, "cannot delete " + p + ": " + ec.message(), p};
        break;
      }
    }
    if (!result.ok()) return result;  // nothing forgotten: the index still describes what is on disk
  }
  Transaction tx(impl_->db);
  Stmt(impl_->db, "DELETE FROM solutions WHERE solution_id = ?").bind(1, id).run();  // files, seats, nodes cascade
  exec(impl_->db, "DELETE FROM spots WHERE spot_id NOT IN (SELECT spot_id FROM solutions)");
  tx.commit();
  return result;
}

std::string error_list_json(const api::Status& st) {
  json::Value v = json::Value::object();
  v.set("schema", json::Value::string("gs.store.list/1"));
  v.set("status", status_json(st));
  v.set("total", json::Value::number(0));
  v.set("records", json::Value::array());
  return json::canonical(v);
}

std::string error_tags_json(const api::Status& st) {
  json::Value v = json::Value::object();
  v.set("schema", json::Value::string("gs.store.tags/1"));
  v.set("status", status_json(st));
  v.set("tags", json::Value::array());
  return json::canonical(v);
}

}  // namespace gs::store
