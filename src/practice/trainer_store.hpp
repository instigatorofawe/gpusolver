// TR5 (docs/design/trainer.md §8, Decision 9): SQLite persistence backend for trainer.sqlite.
// Linked into gpusolver_practice (PRIVATE gpusolver_sqlite) so src/app stays free of SQLite headers.
#pragma once

#include <memory>
#include <string>

#include "gpusolver/api/practice.hpp"

namespace gs::practice {

class TrainerDb {
 public:
  explicit TrainerDb(const std::string& db_path);
  ~TrainerDb();
  TrainerDb(const TrainerDb&) = delete;
  TrainerDb& operator=(const TrainerDb&) = delete;

  const std::string& db_path() const;
  api::Status save_session(const api::TrainerSessionMeta& meta);
  api::Status append_hand(const std::string& session_id, const api::PracticeHandRecord& rec);
  api::TrainerSessionMetaVec list_sessions(api::Status& out);
  api::PracticeHandRecordVec load_hands(const std::string& session_id, api::Status& out);
  api::Status delete_session(const std::string& session_id);
  api::Status export_jsonl(const std::string& session_id, const std::string& out_file);
  api::Status export_hh(const std::string& session_id, const std::string& out_file);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::practice
