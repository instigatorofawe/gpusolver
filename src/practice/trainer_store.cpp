// TR5 (docs/design/trainer.md §8, Decision 9; docs/design/tr2_tr5.md §2.1):
// SQLite persistence backend for trainer.sqlite (sessions + hands, WAL, foreign_keys=ON, non-destructive).
#include "practice/trainer_store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "nav/navigator.hpp"
#include "practice/format.hpp"

namespace gs::practice {

namespace {

#include "practice/trainer_sql.inc"  // kTrainerSql: schemas/gs.trainer.v1.sql

namespace fs = std::filesystem;
using nlohmann::json;

double finite_or_zero(double v) {
  return std::isfinite(v) ? v : 0.0;
}

std::string now_rfc3339() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                tm.tm_hour, tm.tm_min, tm.tm_sec);
  return buf;
}

struct DbError : std::runtime_error {
  api::Code code;
  DbError(api::Code c, const std::string& msg) : std::runtime_error(msg), code(c) {}
};

void exec_sql(sqlite3* db, const char* sql) {
  char* err = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    const std::string msg = err ? err : sqlite3_errmsg(db);
    sqlite3_free(err);
    throw DbError(api::Code::kIo, "trainer.sqlite: " + msg);
  }
}

class Stmt {
 public:
  Stmt(sqlite3* db, const char* sql) : db_(db) {
    if (sqlite3_prepare_v2(db, sql, -1, &st_, nullptr) != SQLITE_OK) {
      throw DbError(api::Code::kInternal, std::string("trainer.sqlite: ") + sqlite3_errmsg(db));
    }
  }
  ~Stmt() { sqlite3_finalize(st_); }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;

  Stmt& bind(int i, const std::string& s) {
    sqlite3_bind_text(st_, i, s.data(), int(s.size()), SQLITE_TRANSIENT);
    return *this;
  }
  Stmt& bind(int i, int64_t v) {
    sqlite3_bind_int64(st_, i, v);
    return *this;
  }
  Stmt& bind(int i, int v) { return bind(i, int64_t(v)); }
  Stmt& bind(int i, double v) {
    sqlite3_bind_double(st_, i, finite_or_zero(v));
    return *this;
  }

  bool step() {
    const int rc = sqlite3_step(st_);
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    const int ext = sqlite3_extended_errcode(db_);
    if (ext == SQLITE_CONSTRAINT_FOREIGNKEY) {
      throw DbError(api::Code::kNotFound, "session not found");
    }
    throw DbError(api::Code::kIo, std::string("trainer.sqlite: ") + sqlite3_errmsg(db_));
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
  int64_t i64(int c) const { return sqlite3_column_int64(st_, c); }
  double dbl(int c) const { return sqlite3_column_double(st_, c); }

 private:
  sqlite3* db_ = nullptr;
  sqlite3_stmt* st_ = nullptr;
};

class Transaction {
 public:
  explicit Transaction(sqlite3* db) : db_(db) { exec_sql(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!done_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void commit() {
    exec_sql(db_, "COMMIT");
    done_ = true;
  }

 private:
  sqlite3* db_ = nullptr;
  bool done_ = false;
};

api::PracticeMode mode_from_string(const std::string& s) {
  if (s == "postflop_drill") return api::PracticeMode::kPostflopDrill;
  if (s == "preflop_drill") return api::PracticeMode::kPreflopDrill;
  if (s == "end_to_end") return api::PracticeMode::kEndToEnd;
  return api::PracticeMode::kPreflopDrill;
}

api::SourceKind source_kind_from_string(const std::string& s) {
  if (s == "preflop") return api::SourceKind::kPreflop;
  if (s == "pushfold") return api::SourceKind::kPushfold;
  if (s == "blueprint_postflop") return api::SourceKind::kBlueprintPostflop;
  if (s == "exact_hu") return api::SourceKind::kExactHu;
  if (s == "exact_mw3") return api::SourceKind::kExactMw3;
  if (s == "abstract_mw3") return api::SourceKind::kAbstractMw3;
  if (s == "equity_settlement") return api::SourceKind::kEquitySettlement;
  return api::SourceKind::kPreflop;
}

api::ActionKind action_kind_from_string(const std::string& s) {
  if (s == "fold") return api::ActionKind::kFold;
  if (s == "check") return api::ActionKind::kCheck;
  if (s == "call") return api::ActionKind::kCall;
  if (s == "bet") return api::ActionKind::kBet;
  if (s == "raise") return api::ActionKind::kRaise;
  if (s == "all_in") return api::ActionKind::kAllIn;
  return api::ActionKind::kCheck;
}

int32_t street_from_string(const std::string& s) {
  if (s == "preflop") return 0;
  if (s == "flop") return 1;
  if (s == "turn") return 2;
  if (s == "river") return 3;
  return 0;
}

std::string street_name_of(int32_t st) {
  switch (st) {
    case 0:
      return "preflop";
    case 1:
      return "flop";
    case 2:
      return "turn";
    default:
      return "river";
  }
}

api::Action action_from_json(const json& j) {
  api::Action a;
  if (!j.is_object()) return a;
  a.kind = action_kind_from_string(j.value("kind", std::string("check")));
  a.seat = j.value("seat", int32_t(0));
  a.street_to = j.value("street_to", int64_t(0));
  a.total_commit = j.value("total_commit", int64_t(0));
  a.pot_fraction = j.value("pot_fraction", 0.0);
  if (j.contains("bucket") && j["bucket"].is_number_integer()) {
    const int b = j["bucket"].get<int>();
    if (b >= int(api::SizeBucket::kNone) && b <= int(api::SizeBucket::kAllIn)) {
      a.bucket = api::SizeBucket(b);
    } else {
      a.bucket = nav::size_bucket(a.kind, a.pot_fraction);
    }
  } else {
    a.bucket = nav::size_bucket(a.kind, a.pot_fraction);
  }
  a.token = j.value("token", std::string());
  a.label = j.value("label", std::string());
  return a;
}

api::PracticeHandRecord record_from_json(const std::string& text) {
  api::PracticeHandRecord rec;
  const json j = json::parse(text);
  if (!j.is_object()) {
    throw DbError(api::Code::kFormat, "record_json is not a JSON object");
  }

  rec.hand_index = j.value("hand_index", uint64_t(0));
  rec.seed = j.value("seed", uint64_t(0));
  rec.mode = mode_from_string(j.value("mode", std::string("preflop_drill")));
  rec.start_path = j.value("start_path", std::string("-"));
  rec.num_seats = j.value("num_seats", int32_t(0));
  rec.hero_seat = j.value("hero_seat", int32_t(0));
  rec.bb = j.value("bb", int64_t(0));
  rec.pot_type = j.value("pot_type", std::string());

  if (j.contains("seats") && j["seats"].is_array()) {
    const auto& seats = j["seats"];
    if (rec.num_seats <= 0) rec.num_seats = int32_t(seats.size());
    rec.seat_ids.reserve(seats.size());
    rec.starting_stacks.reserve(seats.size());
    rec.blinds_and_antes.reserve(seats.size());
    rec.hole_combos.reserve(seats.size());
    rec.net_chips.reserve(seats.size());
    for (const auto& s : seats) {
      if (!s.is_object()) continue;
      rec.seat_ids.push_back(s.value("id", std::string()));
      rec.starting_stacks.push_back(s.value("starting_stack", int64_t(0)));
      rec.blinds_and_antes.push_back(s.value("blinds_and_antes", int64_t(0)));
      rec.hole_combos.push_back(s.value("combo", int32_t(-1)));
      rec.net_chips.push_back(s.value("net_chips", 0.0));
    }
  }

  if (j.contains("board") && j["board"].is_object()) {
    const auto& b = j["board"];
    if (b.contains("indices") && b["indices"].is_array()) {
      for (const auto& c : b["indices"]) {
        if (c.is_number_integer()) rec.board.push_back(c.get<int32_t>());
      }
    }
  }

  if (j.contains("decisions") && j["decisions"].is_array()) {
    rec.decisions.reserve(j["decisions"].size());
    for (const auto& dj : j["decisions"]) {
      if (!dj.is_object()) continue;
      api::PracticeDecision d;
      if (dj.contains("street_index") && dj["street_index"].is_number_integer()) {
        d.street = dj["street_index"].get<int32_t>();
      } else {
        d.street = street_from_string(dj.value("street", std::string("preflop")));
      }
      d.seat = dj.value("seat", int32_t(0));
      d.is_hero = dj.value("is_hero", false);
      d.path = dj.value("path", std::string());
      d.source_label = dj.value("source_label", std::string());
      d.source_kind = source_kind_from_string(dj.value("source_kind", std::string("preflop")));
      d.chosen_index = dj.value("chosen_index", int32_t(0));
      if (dj.contains("chosen_action")) {
        d.chosen_action = action_from_json(dj["chosen_action"]);
      }
      if (dj.contains("actions") && dj["actions"].is_array()) {
        d.actions.reserve(dj["actions"].size());
        for (const auto& aj : dj["actions"]) d.actions.push_back(action_from_json(aj));
      }
      if (dj.contains("probs") && dj["probs"].is_array()) {
        d.probs.reserve(dj["probs"].size());
        for (const auto& pj : dj["probs"]) {
          d.probs.push_back(pj.is_number() ? pj.get<float>() : 0.0f);
        }
      }
      d.has_ev_loss = dj.value("has_ev_loss", false);
      d.values_estimated = dj.value("values_estimated", false);
      d.ev_strategy = dj.value("ev_strategy", 0.0);
      d.ev_chosen = dj.value("ev_chosen", 0.0);
      d.ev_loss = dj.value("ev_loss", 0.0);
      d.ev_se = dj.value("ev_se", 0.0);
      rec.decisions.push_back(std::move(d));
    }
  }

  if (j.contains("settlement") && j["settlement"].is_object()) {
    const auto& st = j["settlement"];
    rec.settlement_kind = st.value("kind", std::string());
    rec.rake_paid = st.value("rake_paid", 0.0);
    if (st.contains("net_chips") && st["net_chips"].is_array()) {
      rec.net_chips.clear();
      rec.net_chips.reserve(st["net_chips"].size());
      for (const auto& v : st["net_chips"]) {
        rec.net_chips.push_back(v.is_number() ? v.get<double>() : 0.0);
      }
    }
  }

  if (j.contains("score") && j["score"].is_object()) {
    const auto& sc = j["score"];
    rec.score.actual_chips = sc.value("actual_chips", 0.0);
    rec.score.actual_bb = sc.value("actual_bb", 0.0);
    rec.score.allin_adj_chips = sc.value("allin_adj_chips", 0.0);
    rec.score.allin_adj_bb = sc.value("allin_adj_bb", 0.0);
    rec.score.was_allin_before_river = sc.value("was_allin_before_river", false);
    rec.score.aivat_chips = sc.value("aivat_chips", 0.0);
    rec.score.aivat_bb = sc.value("aivat_bb", 0.0);
    rec.score.aivat_correction_chips = sc.value("aivat_correction_chips", 0.0);
    rec.score.has_aivat = sc.value("has_aivat", false);
    rec.score.aivat_estimated = sc.value("aivat_estimated", false);
    rec.score.total_ev_loss_chips = sc.value("total_ev_loss_chips", 0.0);
    rec.score.total_ev_loss_bb = sc.value("total_ev_loss_bb", 0.0);
    rec.score.has_ev_loss = sc.value("has_ev_loss", false);
  }

  return rec;
}

std::string final_street_of(const api::PracticeHandRecord& rec) {
  int32_t st = 0;
  if (rec.board.size() >= 5) st = 3;
  else if (rec.board.size() == 4) st = 2;
  else if (rec.board.size() == 3) st = 1;
  for (const auto& d : rec.decisions) {
    if (d.street > st) st = d.street;
  }
  return street_name_of(st);
}

std::string source_label_of(const api::PracticeHandRecord& rec) {
  for (auto it = rec.decisions.rbegin(); it != rec.decisions.rend(); ++it) {
    if (!it->source_label.empty()) return it->source_label;
  }
  return {};
}

}  // namespace

struct TrainerDb::Impl {
  std::string path;
  sqlite3* db = nullptr;
  std::mutex mu;

  explicit Impl(std::string p) : path(std::move(p)) {
    if (path.empty()) {
      throw DbError(api::Code::kInvalidArgument, "trainer.sqlite path is empty");
    }
    const fs::path fsp(path);
    const fs::path parent = fsp.parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      fs::create_directories(parent, ec);
      if (ec) {
        throw DbError(api::Code::kIo, "cannot create directory " + parent.string() + ": " + ec.message());
      }
    }

    const int rc = sqlite3_open_v2(path.c_str(), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
      const std::string msg = db ? sqlite3_errmsg(db) : "cannot open database";
      close();
      throw DbError(api::Code::kIo, "trainer.sqlite (" + path + "): " + msg);
    }

    try {
      sqlite3_busy_timeout(db, 5000);
      exec_sql(db, "PRAGMA busy_timeout = 5000");
      exec_sql(db, "PRAGMA journal_mode = WAL");
      exec_sql(db, "PRAGMA foreign_keys = ON");

      int64_t version = 0;
      {
        Stmt s(db, "PRAGMA user_version");
        if (s.step()) version = s.i64(0);
      }
      // Non-destructive initialization: never drop existing tables or downgrade user_version.
      if (version == 0) {
        Transaction tx(db);
        exec_sql(db, kTrainerSql);
        tx.commit();
      }
    } catch (...) {
      close();
      throw;
    }
  }

  ~Impl() { close(); }

  void close() {
    if (db) {
      sqlite3_close_v2(db);
      db = nullptr;
    }
  }
};

TrainerDb::TrainerDb(const std::string& db_path) : impl_(std::make_unique<Impl>(db_path)) {}
TrainerDb::~TrainerDb() = default;

const std::string& TrainerDb::db_path() const { return impl_->path; }

api::Status TrainerDb::save_session(const api::TrainerSessionMeta& meta) {
  if (meta.session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    const std::string created = meta.created.empty() ? now_rfc3339() : meta.created;
    const std::string pf_json = json(meta.postflop_paths).dump();
    const std::string start_path = meta.start_path.empty() ? std::string("-") : meta.start_path;
    const std::string fb_mode = meta.feedback_mode.empty() ? std::string("practice") : meta.feedback_mode;

    // Use UPSERT (ON CONFLICT DO UPDATE) rather than INSERT OR REPLACE so updating session metadata
    // never triggers ON DELETE CASCADE on the hands table. Preserve existing created timestamp when
    // meta.created is empty.
    Stmt st(impl_->db,
            "INSERT INTO sessions ("
            "  session_id, created, name, mode, primary_path, postflop_paths_json,"
            "  start_path, rotation, hero_seat, seed, feedback_mode, flop_draw,"
            "  hands, actual_bb, allin_adj_bb, aivat_bb, ev_loss_bb"
            ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17) "
            "ON CONFLICT(session_id) DO UPDATE SET "
            "  created = CASE WHEN ?18 <> '' THEN ?18 ELSE sessions.created END,"
            "  name = excluded.name,"
            "  mode = excluded.mode,"
            "  primary_path = excluded.primary_path,"
            "  postflop_paths_json = excluded.postflop_paths_json,"
            "  start_path = excluded.start_path,"
            "  rotation = excluded.rotation,"
            "  hero_seat = excluded.hero_seat,"
            "  seed = excluded.seed,"
            "  feedback_mode = excluded.feedback_mode,"
            "  flop_draw = excluded.flop_draw,"
            "  hands = excluded.hands,"
            "  actual_bb = excluded.actual_bb,"
            "  allin_adj_bb = excluded.allin_adj_bb,"
            "  aivat_bb = excluded.aivat_bb,"
            "  ev_loss_bb = excluded.ev_loss_bb");
    st.bind(1, meta.session_id)
        .bind(2, created)
        .bind(3, meta.name)
        .bind(4, int(meta.mode))
        .bind(5, meta.primary_path)
        .bind(6, pf_json)
        .bind(7, start_path)
        .bind(8, int(meta.rotation))
        .bind(9, int(meta.hero_seat))
        .bind(10, static_cast<int64_t>(meta.seed))
        .bind(11, fb_mode)
        .bind(12, int(meta.flop_draw))
        .bind(13, static_cast<int64_t>(meta.hands))
        .bind(14, meta.actual_bb)
        .bind(15, meta.allin_adj_bb)
        .bind(16, meta.aivat_bb)
        .bind(17, meta.ev_loss_bb)
        .bind(18, meta.created);
    st.run();
    return {};
  } catch (const DbError& e) {
    return {e.code, e.what(), ""};
  } catch (const std::exception& e) {
    return {api::Code::kInternal, e.what(), ""};
  }
}

api::Status TrainerDb::append_hand(const std::string& session_id, const api::PracticeHandRecord& rec) {
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    const std::string played_at = now_rfc3339();
    const std::string seat_id =
        (rec.hero_seat >= 0 && size_t(rec.hero_seat) < rec.seat_ids.size()) ? rec.seat_ids[size_t(rec.hero_seat)] : "";
    const std::string final_st = final_street_of(rec);
    const std::string src_lbl = source_label_of(rec);
    const double actual_bb = finite_or_zero(rec.score.actual_bb);
    const double allin_bb = finite_or_zero(rec.score.allin_adj_bb);
    const double aivat_bb = rec.score.has_aivat ? finite_or_zero(rec.score.aivat_bb) : actual_bb;
    const double ev_loss_bb = rec.score.has_ev_loss ? finite_or_zero(rec.score.total_ev_loss_bb) : 0.0;
    const std::string rec_json = record_to_json(rec);

    Transaction tx(impl_->db);
    {
      Stmt ins(impl_->db,
               "INSERT OR REPLACE INTO hands ("
               "  session_id, hand_index, seed, played_at, hero_seat, seat_id, pot_type,"
               "  final_street, source_label, actual_bb, allin_adj_bb, aivat_bb, ev_loss_bb, record_json"
               ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)");
      ins.bind(1, session_id)
          .bind(2, static_cast<int64_t>(rec.hand_index))
          .bind(3, static_cast<int64_t>(rec.seed))
          .bind(4, played_at)
          .bind(5, int(rec.hero_seat))
          .bind(6, seat_id)
          .bind(7, rec.pot_type)
          .bind(8, final_st)
          .bind(9, src_lbl)
          .bind(10, actual_bb)
          .bind(11, allin_bb)
          .bind(12, aivat_bb)
          .bind(13, ev_loss_bb)
          .bind(14, rec_json);
      ins.run();
    }
    {
      Stmt upd(impl_->db,
               "UPDATE sessions SET "
               "  hands = (SELECT count(*) FROM hands WHERE session_id = ?1),"
               "  actual_bb = COALESCE((SELECT sum(actual_bb) FROM hands WHERE session_id = ?1), 0.0),"
               "  allin_adj_bb = COALESCE((SELECT sum(allin_adj_bb) FROM hands WHERE session_id = ?1), 0.0),"
               "  aivat_bb = COALESCE((SELECT sum(aivat_bb) FROM hands WHERE session_id = ?1), 0.0),"
               "  ev_loss_bb = COALESCE((SELECT sum(ev_loss_bb) FROM hands WHERE session_id = ?1), 0.0) "
               "WHERE session_id = ?1");
      upd.bind(1, session_id);
      upd.run();
    }
    tx.commit();
    return {};
  } catch (const DbError& e) {
    return {e.code, e.what(), ""};
  } catch (const std::exception& e) {
    return {api::Code::kInternal, e.what(), ""};
  }
}

api::TrainerSessionMetaVec TrainerDb::list_sessions(api::Status& out) {
  out = {};
  api::TrainerSessionMetaVec result;
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stmt st(impl_->db,
            "SELECT session_id, created, name, mode, primary_path, postflop_paths_json,"
            "       start_path, rotation, hero_seat, seed, feedback_mode, flop_draw,"
            "       hands, actual_bb, allin_adj_bb, aivat_bb, ev_loss_bb "
            "FROM sessions ORDER BY created DESC, session_id DESC");
    while (st.step()) {
      api::TrainerSessionMeta m;
      m.session_id = st.text(0);
      m.created = st.text(1);
      m.name = st.text(2);
      m.mode = api::PracticeMode(int32_t(st.i64(3)));
      m.primary_path = st.text(4);
      const std::string pf_json = st.text(5);
      if (!pf_json.empty()) {
        const json arr = json::parse(pf_json, nullptr, false);
        if (arr.is_array()) {
          for (const auto& item : arr) {
            if (item.is_string()) m.postflop_paths.push_back(item.get<std::string>());
          }
        }
      }
      m.start_path = st.text(6);
      m.rotation = api::SeatRotation(int32_t(st.i64(7)));
      m.hero_seat = int32_t(st.i64(8));
      m.seed = static_cast<uint64_t>(st.i64(9));
      m.feedback_mode = st.text(10);
      m.flop_draw = api::FlopDrawMode(int32_t(st.i64(11)));
      m.hands = static_cast<uint64_t>(std::max<int64_t>(0, st.i64(12)));
      m.actual_bb = st.dbl(13);
      m.allin_adj_bb = st.dbl(14);
      m.aivat_bb = st.dbl(15);
      m.ev_loss_bb = st.dbl(16);
      result.push_back(std::move(m));
    }
  } catch (const DbError& e) {
    out = {e.code, e.what(), ""};
    result.clear();
  } catch (const std::exception& e) {
    out = {api::Code::kInternal, e.what(), ""};
    result.clear();
  }
  return result;
}

api::PracticeHandRecordVec TrainerDb::load_hands(const std::string& session_id, api::Status& out) {
  out = {};
  api::PracticeHandRecordVec result;
  if (session_id.empty()) {
    out = {api::Code::kInvalidArgument, "session_id is empty", ""};
    return result;
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stmt st(impl_->db, "SELECT record_json FROM hands WHERE session_id = ?1 ORDER BY hand_index ASC");
    st.bind(1, session_id);
    while (st.step()) {
      result.push_back(record_from_json(st.text(0)));
    }
  } catch (const DbError& e) {
    out = {e.code, e.what(), ""};
    result.clear();
  } catch (const json::exception& e) {
    out = {api::Code::kFormat, std::string("trainer.sqlite: invalid record_json: ") + e.what(), ""};
    result.clear();
  } catch (const std::exception& e) {
    out = {api::Code::kInternal, e.what(), ""};
    result.clear();
  }
  return result;
}

api::Status TrainerDb::delete_session(const std::string& session_id) {
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stmt st(impl_->db, "DELETE FROM sessions WHERE session_id = ?1");
    st.bind(1, session_id);
    st.run();
    return {};
  } catch (const DbError& e) {
    return {e.code, e.what(), ""};
  } catch (const std::exception& e) {
    return {api::Code::kInternal, e.what(), ""};
  }
}

api::Status TrainerDb::export_jsonl(const std::string& session_id, const std::string& out_file) {
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  if (out_file.empty()) {
    return {api::Code::kInvalidArgument, "out_file is empty", ""};
  }
  try {
    std::vector<std::string> lines;
    {
      std::lock_guard<std::mutex> lk(impl_->mu);
      {
        Stmt chk(impl_->db, "SELECT 1 FROM sessions WHERE session_id = ?1");
        chk.bind(1, session_id);
        if (!chk.step()) {
          return {api::Code::kNotFound, "session not found: " + session_id, session_id};
        }
      }
      Stmt st(impl_->db, "SELECT record_json FROM hands WHERE session_id = ?1 ORDER BY hand_index ASC");
      st.bind(1, session_id);
      while (st.step()) {
        std::string line = st.text(0);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        lines.push_back(std::move(line));
      }
    }

    const fs::path dst_path(out_file);
    const fs::path tmp_path(out_file + ".tmp");
    {
      std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        return {api::Code::kIo, "cannot write " + tmp_path.string(), out_file};
      }
      for (const std::string& line : lines) {
        ofs << line << '\n';
      }
      ofs.flush();
      if (!ofs) {
        ofs.close();
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return {api::Code::kIo, "write failed: " + out_file, out_file};
      }
    }
    std::error_code ec;
    fs::rename(tmp_path, dst_path, ec);
    if (ec) {
      std::error_code rm_ec;
      fs::remove(tmp_path, rm_ec);
      return {api::Code::kIo, "cannot rename " + tmp_path.string() + ": " + ec.message(), out_file};
    }
    return {};
  } catch (const DbError& e) {
    return {e.code, e.what(), ""};
  } catch (const std::exception& e) {
    return {api::Code::kInternal, e.what(), ""};
  }
}

api::Status TrainerDb::export_hh(const std::string& session_id, const std::string& out_file) {
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  if (out_file.empty()) {
    return {api::Code::kInvalidArgument, "out_file is empty", ""};
  }
  try {
    api::PracticeHandRecordVec hands;
    {
      std::lock_guard<std::mutex> lk(impl_->mu);
      {
        Stmt chk(impl_->db, "SELECT 1 FROM sessions WHERE session_id = ?1");
        chk.bind(1, session_id);
        if (!chk.step()) {
          return {api::Code::kNotFound, "session not found: " + session_id, session_id};
        }
      }
      Stmt st(impl_->db, "SELECT record_json FROM hands WHERE session_id = ?1 ORDER BY hand_index ASC");
      st.bind(1, session_id);
      while (st.step()) {
        hands.push_back(record_from_json(st.text(0)));
      }
    }

    const fs::path dst_path(out_file);
    const fs::path tmp_path(out_file + ".tmp");
    {
      std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        return {api::Code::kIo, "cannot write " + tmp_path.string(), out_file};
      }
      for (size_t i = 0; i < hands.size(); ++i) {
        std::string txt = record_to_text_hh(hands[i]);
        while (!txt.empty() && txt.back() == '\n') txt.pop_back();
        if (i > 0) ofs << '\n';
        ofs << txt << '\n';
      }
      ofs.flush();
      if (!ofs) {
        ofs.close();
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return {api::Code::kIo, "write failed: " + out_file, out_file};
      }
    }
    std::error_code ec;
    fs::rename(tmp_path, dst_path, ec);
    if (ec) {
      std::error_code rm_ec;
      fs::remove(tmp_path, rm_ec);
      return {api::Code::kIo, "cannot rename " + tmp_path.string() + ": " + ec.message(), out_file};
    }
    return {};
  } catch (const DbError& e) {
    return {e.code, e.what(), ""};
  } catch (const json::exception& e) {
    return {api::Code::kFormat, std::string("trainer.sqlite: invalid record_json: ") + e.what(), ""};
  } catch (const std::exception& e) {
    return {api::Code::kInternal, e.what(), ""};
  }
}

}  // namespace gs::practice
