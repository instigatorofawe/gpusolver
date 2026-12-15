// gs::api::PracticeTable noexcept facade (TR1 + TR3, docs/design/trainer.md §7.1, §7.3).
//
// Wraps gs::practice::Table, gs::practice::make_backend_source, gs::practice::record_to_json,
// gs::practice::record_to_text_hh, and gs::practice::aggregate_records behind the noexcept C++ / Swift
// reference-counted API declared in include/gpusolver/api/practice.hpp.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "api/internal.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/practice.hpp"
#include "practice/format.hpp"
#include "practice/lean_reader.hpp"
#include "practice/scoring.hpp"
#include "practice/source.hpp"
#include "practice/table.hpp"
#include "practice/trainer_store.hpp"

namespace gs::api {

struct PracticeTable::Impl {
  std::atomic<int32_t> rc{1};
  mutable std::mutex mu;
  practice::Table table;
};

PracticeTable::PracticeTable() noexcept : impl_(nullptr) {}
PracticeTable::~PracticeTable() { delete impl_; }

namespace {

void set_status_safe(Status& dst, Code code, const char* msg) noexcept {
  dst.code = code;
  dst.location.clear();
  try {
    dst.message = msg ? msg : "";
  } catch (...) {
    dst.message.clear();
  }
}

template <class T, class F>
T guarded_status(F&& f) noexcept {
  try {
    return f();
  } catch (const std::bad_alloc&) {
    T r;
    set_status_safe(r.status, Code::kOutOfMemory, "out of memory");
    return r;
  } catch (const std::invalid_argument& e) {
    T r;
    set_status_safe(r.status, Code::kInvalidArgument, e.what());
    return r;
  } catch (const std::exception& e) {
    T r;
    set_status_safe(r.status, Code::kInternal, e.what());
    return r;
  } catch (...) {
    T r;
    set_status_safe(r.status, Code::kInternal, "unknown error");
    return r;
  }
}

template <class F>
Status guarded_code(F&& f) noexcept {
  try {
    return f();
  } catch (const std::bad_alloc&) {
    Status s;
    set_status_safe(s, Code::kOutOfMemory, "out of memory");
    return s;
  } catch (const std::invalid_argument& e) {
    Status s;
    set_status_safe(s, Code::kInvalidArgument, e.what());
    return s;
  } catch (const std::exception& e) {
    Status s;
    set_status_safe(s, Code::kInternal, e.what());
    return s;
  } catch (...) {
    Status s;
    set_status_safe(s, Code::kInternal, "unknown error");
    return s;
  }
}

template <class T, class F>
T guarded_value(F&& f) noexcept {
  try {
    return f();
  } catch (...) {
    return T{};
  }
}

practice::SolutionHandle make_handle(Solution* s) {
  practice::SolutionHandle h;
  h.run = [s](uint64_t epoch, const std::function<void(session::SolveBackend&)>& fn) -> Code {
    return detail::SolutionAccess::run(*s, epoch, fn);
  };
  h.spot_json = s->spot_json();
  h.provenance_json = s->provenance_json();
  h.capabilities = s->capabilities();
  h.retain = [s]() { gs_api_solution_retain(s); };
  h.release = [s]() { gs_api_solution_release(s); };
  return h;
}

std::shared_ptr<practice::Source> open_file_source(const std::string& file, Status& st) {
  st = {};
  if (file.empty()) {
    set_status_safe(st, Code::kInvalidArgument, "solution file path is empty");
    return nullptr;
  }
  if (practice::can_open_lean(file)) {
    return practice::open_lean_source(file, st);
  }
  std::unique_ptr<Solution, decltype(&gs_api_solution_release)> sol(
      solution_open(file, kLoadBrowseOnly, st), &gs_api_solution_release);
  if (!sol) return nullptr;
  return practice::make_backend_source(make_handle(sol.get()), st);
}

}  // namespace

PracticeTable* practice_open(Solution* primary, const SolutionPtrVec& postflop_solutions,
                             const PracticeOptions& opts, Status& out) noexcept {
  out = {};
  if (!primary) {
    set_status_safe(out, Code::kInvalidArgument, "primary solution is null");
    return nullptr;
  }
  try {
    Status st;
    std::shared_ptr<practice::Source> primary_src = practice::make_backend_source(make_handle(primary), st);
    if (!st.ok() || !primary_src) {
      if (!st.ok()) {
        out = std::move(st);
      } else {
        set_status_safe(out, Code::kInternal, "failed to create primary practice source");
      }
      return nullptr;
    }

    std::vector<std::shared_ptr<practice::Source>> pf_sources;
    pf_sources.reserve(postflop_solutions.size());
    for (Solution* pf : postflop_solutions) {
      if (!pf) {
        set_status_safe(out, Code::kInvalidArgument, "postflop solution is null");
        return nullptr;
      }
      Status pf_st;
      std::shared_ptr<practice::Source> pf_src = practice::make_backend_source(make_handle(pf), pf_st);
      if (!pf_st.ok() || !pf_src) {
        if (!pf_st.ok()) {
          out = std::move(pf_st);
        } else {
          set_status_safe(out, Code::kInternal, "failed to create postflop practice source");
        }
        return nullptr;
      }
      pf_sources.push_back(std::move(pf_src));
    }

    auto impl = std::make_unique<PracticeTable::Impl>();
    out = impl->table.init(std::move(primary_src), std::move(pf_sources), opts);
    if (!out.ok()) return nullptr;

    PracticeTable* pt = new PracticeTable();
    pt->impl_ = impl.release();
    return pt;
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
  } catch (const std::invalid_argument& e) {
    set_status_safe(out, Code::kInvalidArgument, e.what());
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "practice_open failed");
  }
  return nullptr;
}

PracticeTable* practice_open(Solution* primary, const PracticeOptions& opts, Status& out) noexcept {
  return practice_open(primary, SolutionPtrVec{}, opts, out);
}

PracticeTable* practice_open_files(const std::string& primary_file, const StringVec& postflop_files,
                                   const PracticeOptions& opts, Status& out) noexcept {
  out = {};
  if (primary_file.empty()) {
    set_status_safe(out, Code::kInvalidArgument, "primary_file is empty");
    return nullptr;
  }
  try {
    Status st;
    std::shared_ptr<practice::Source> primary_src = open_file_source(primary_file, st);
    if (!st.ok() || !primary_src) {
      if (!st.ok()) {
        out = std::move(st);
      } else {
        set_status_safe(out, Code::kInternal, "failed to open primary practice source");
      }
      return nullptr;
    }

    std::vector<std::shared_ptr<practice::Source>> pf_sources;
    pf_sources.reserve(postflop_files.size());
    for (const std::string& pf_file : postflop_files) {
      Status pf_st;
      std::shared_ptr<practice::Source> pf_src = open_file_source(pf_file, pf_st);
      if (!pf_st.ok() || !pf_src) {
        if (!pf_st.ok()) {
          out = std::move(pf_st);
        } else {
          set_status_safe(out, Code::kInternal, "failed to open postflop practice source");
        }
        return nullptr;
      }
      pf_sources.push_back(std::move(pf_src));
    }

    auto impl = std::make_unique<PracticeTable::Impl>();
    out = impl->table.init(std::move(primary_src), std::move(pf_sources), opts);
    if (!out.ok()) return nullptr;

    PracticeTable* pt = new PracticeTable();
    pt->impl_ = impl.release();
    return pt;
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
  } catch (const std::invalid_argument& e) {
    set_status_safe(out, Code::kInvalidArgument, e.what());
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "practice_open_files failed");
  }
  return nullptr;
}

PracticeState PracticeTable::deal() noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.deal();
  });
}

PracticeState PracticeTable::deal_seed(uint64_t hand_seed) noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.deal_seed(hand_seed);
  });
}

PracticeState PracticeTable::state() const noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.state();
  });
}

PracticeState PracticeTable::act(int32_t action_index) noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.act(action_index);
  });
}

PracticeState PracticeTable::bot_step() noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.bot_step();
  });
}

PracticeState PracticeTable::step_to_hero() noexcept {
  return guarded_status<PracticeState>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.step_to_hero();
  });
}

PracticeDecision PracticeTable::last_decision() const noexcept {
  return guarded_value<PracticeDecision>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.last_decision();
  });
}

HandRow PracticeTable::hero_row(bool want_values) const noexcept {
  return guarded_status<HandRow>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.hero_row(want_values);
  });
}

PracticeHandRecord PracticeTable::record() const noexcept {
  return guarded_status<PracticeHandRecord>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.record();
  });
}

PracticeSessionStats PracticeTable::stats() const noexcept {
  return guarded_value<PracticeSessionStats>([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.stats();
  });
}

Status PracticeTable::reset_stats() noexcept {
  return guarded_code([&] {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->table.reset_stats();
  });
}

std::string practice_record_json(const PracticeHandRecord& rec) noexcept {
  return guarded_value<std::string>([&] { return practice::record_to_json(rec); });
}

std::string practice_record_text(const PracticeHandRecord& rec) noexcept {
  return guarded_value<std::string>([&] { return practice::record_to_text_hh(rec); });
}

PracticeSessionStats practice_aggregate(const PracticeHandRecordVec& records) noexcept {
  return guarded_value<PracticeSessionStats>([&] {
    return practice::aggregate_records(std::span<const PracticeHandRecord>(records.data(), records.size()));
  });
}

// ---------------------------------------------------------------------------------------------------------
// TrainerStore (TR5: persistent trainer.sqlite facade)
// ---------------------------------------------------------------------------------------------------------
struct TrainerStore::Impl {
  std::atomic<int32_t> rc{1};
  std::string path;
  std::unique_ptr<practice::TrainerDb> db;
};

TrainerStore::TrainerStore() noexcept : impl_(nullptr) {}
TrainerStore::~TrainerStore() { delete impl_; }

TrainerStore* trainer_store_open(const std::string& db_path, Status& out) noexcept {
  out = {};
  if (db_path.empty()) {
    set_status_safe(out, Code::kInvalidArgument, "db_path is empty");
    return nullptr;
  }
  try {
    auto db = std::make_unique<practice::TrainerDb>(db_path);
    auto impl = std::make_unique<TrainerStore::Impl>();
    impl->path = db->db_path();
    impl->db = std::move(db);
    TrainerStore* s = new TrainerStore();
    s->impl_ = impl.release();
    return s;
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "trainer_store_open: out of memory");
  } catch (const std::invalid_argument& e) {
    set_status_safe(out, Code::kInvalidArgument, e.what());
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kIo, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "trainer_store_open failed");
  }
  return nullptr;
}

Status TrainerStore::save_session(const TrainerSessionMeta& meta) noexcept {
  return guarded_code([&] { return impl_->db->save_session(meta); });
}

Status TrainerStore::append_hand(const std::string& session_id, const PracticeHandRecord& rec) noexcept {
  return guarded_code([&] { return impl_->db->append_hand(session_id, rec); });
}

TrainerSessionMetaVec TrainerStore::list_sessions(Status& out) noexcept {
  out = {};
  try {
    return impl_->db->list_sessions(out);
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "list_sessions failed");
  }
  return {};
}

PracticeHandRecordVec TrainerStore::load_hands(const std::string& session_id, Status& out) noexcept {
  out = {};
  try {
    return impl_->db->load_hands(session_id, out);
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "load_hands failed");
  }
  return {};
}

Status TrainerStore::delete_session(const std::string& session_id) noexcept {
  return guarded_code([&] { return impl_->db->delete_session(session_id); });
}

Status TrainerStore::export_jsonl(const std::string& session_id, const std::string& out_file) noexcept {
  return guarded_code([&] { return impl_->db->export_jsonl(session_id, out_file); });
}

Status TrainerStore::export_hh(const std::string& session_id, const std::string& out_file) noexcept {
  return guarded_code([&] { return impl_->db->export_hh(session_id, out_file); });
}

std::string TrainerStore::db_path() const noexcept {
  return guarded_value<std::string>([&] { return impl_->path; });
}

}  // namespace gs::api

// ---------------------------------------------------------------------------------------------------------
// Retain / release (global scope, matching facade.cpp / store_api.cpp)
// ---------------------------------------------------------------------------------------------------------
void gs_api_practice_retain(gs::api::PracticeTable* t) noexcept {
  if (t && t->impl_) t->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}

void gs_api_practice_release(gs::api::PracticeTable* t) noexcept {
  if (t && t->impl_ && t->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete t;
}

void gs_api_trainer_store_retain(gs::api::TrainerStore* s) noexcept {
  if (s && s->impl_) s->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}

void gs_api_trainer_store_release(gs::api::TrainerStore* s) noexcept {
  if (s && s->impl_ && s->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}
