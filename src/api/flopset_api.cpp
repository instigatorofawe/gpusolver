// TR4 (docs/design/trainer.md §7.4, Decision 10; docs/design/tr4.md):
// gs::api facade for representative flop subsets and the resumable flop-set batch runner (FlopSetJob).
// Every public function and method is strictly noexcept.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/cards.hpp"
#include "nlohmann/json.hpp"
#include "practice/flop_subsets.hpp"
#include "spot/spot.hpp"

namespace gs::api {

namespace {

using Clock = std::chrono::steady_clock;

void set_status_safe(Status& dst, Code code, const char* msg, const char* loc = "") noexcept {
  dst.code = code;
  try {
    dst.message = msg ? msg : "";
    dst.location = loc ? loc : "";
  } catch (...) {
    dst.message.clear();
    dst.location.clear();
  }
}

void set_status_safe(Status& dst, Code code, const std::string& msg, const std::string& loc = "") noexcept {
  dst.code = code;
  try {
    dst.message = msg;
    dst.location = loc;
  } catch (...) {
    dst.message.clear();
    dst.location.clear();
  }
}

const char* save_mode_name(SaveMode mode) noexcept {
  switch (mode) {
    case SaveMode::kFull: return "full";
    case SaveMode::kStandard: return "standard";
    case SaveMode::kNoRivers: return "no_rivers";
    case SaveMode::kNoTurns: return "no_turns";
    case SaveMode::kPreflopOnly: return "preflop_only";
    case SaveMode::kLean: return "lean";
  }
  return "lean";
}

bool parse_save_mode_str(const std::string& s, SaveMode& out) noexcept {
  if (s == "full") {
    out = SaveMode::kFull;
    return true;
  }
  if (s == "standard") {
    out = SaveMode::kStandard;
    return true;
  }
  if (s == "no_rivers" || s == "no-rivers") {
    out = SaveMode::kNoRivers;
    return true;
  }
  if (s == "no_turns" || s == "no-turns") {
    out = SaveMode::kNoTurns;
    return true;
  }
  if (s == "preflop_only" || s == "preflop-only") {
    out = SaveMode::kPreflopOnly;
    return true;
  }
  if (s == "lean") {
    out = SaveMode::kLean;
    return true;
  }
  return false;
}

const char* perf_name(Performance perf) noexcept {
  switch (perf) {
    case Performance::kBackground: return "background";
    case Performance::kBalanced: return "balanced";
    case Performance::kMax: return "max";
  }
  return "balanced";
}

uint64_t current_pid() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

bool json_to_i32(const nlohmann::json& v, int32_t& out) noexcept {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u > uint64_t(std::numeric_limits<int32_t>::max())) return false;
    out = int32_t(u);
    return true;
  }
  if (v.is_number_integer()) {
    const int64_t s = v.get<int64_t>();
    if (s < int64_t(std::numeric_limits<int32_t>::min()) || s > int64_t(std::numeric_limits<int32_t>::max())) {
      return false;
    }
    out = int32_t(s);
    return true;
  }
  return false;
}

bool json_to_u32(const nlohmann::json& v, uint32_t& out) noexcept {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u > uint64_t(std::numeric_limits<uint32_t>::max())) return false;
    out = uint32_t(u);
    return true;
  }
  if (v.is_number_integer()) {
    const int64_t s = v.get<int64_t>();
    if (s < 0 || s > int64_t(std::numeric_limits<uint32_t>::max())) return false;
    out = uint32_t(s);
    return true;
  }
  return false;
}

void load_manifest_internal(const std::string& manifest_or_dir, FlopSetProgress& p,
                            std::string* save_mode_out) noexcept;

const char* item_state_name(FlopItemState s, bool for_manifest) noexcept {
  switch (s) {
    case FlopItemState::kPending: return "pending";
    case FlopItemState::kRunning: return "running";
    case FlopItemState::kDone: return "done";
    case FlopItemState::kFailed: return "failed";
    case FlopItemState::kSkipped: return for_manifest ? "done" : "skipped";
  }
  return "pending";
}

bool parse_item_state(const std::string& s, FlopItemState& out) noexcept {
  if (s == "pending") {
    out = FlopItemState::kPending;
    return true;
  }
  if (s == "running") {
    out = FlopItemState::kRunning;
    return true;
  }
  if (s == "done") {
    out = FlopItemState::kDone;
    return true;
  }
  if (s == "failed") {
    out = FlopItemState::kFailed;
    return true;
  }
  if (s == "skipped") {
    out = FlopItemState::kSkipped;
    return true;
  }
  return false;
}

bool is_job_terminal(JobState s) noexcept {
  return s == JobState::kStopped || s == JobState::kFinished || s == JobState::kFailed || s == JobState::kClosed;
}

double extract_exploitability_pct(const MetricVec& metrics) noexcept {
  for (const Metric& m : metrics) {
    if (m.id == "exploitability_pct") return m.value;
  }
  for (const Metric& m : metrics) {
    if (m.id == "nashconv_pct") return m.value;
  }
  return -1.0;
}

std::string auto_engine_for_spot(const nlohmann::json& spot_obj) {
  if (spot_obj.contains("game") && spot_obj["game"].is_object()) {
    const auto& g = spot_obj["game"];
    if (g.contains("variant") && g["variant"].is_string()) {
      const std::string v = g["variant"].get<std::string>();
      if (v == "plo4" || v == "plo5" || v == "plo6") return "hu_postflop_omaha";
    }
  }
  if (spot_obj.contains("seats") && spot_obj["seats"].is_array() && spot_obj["seats"].size() == 3) {
    return "mw3_postflop";
  }
  return "hu_postflop";
}

std::string build_blueprint_proj_path(const std::string& bp_path, const std::string& board) {
  std::string base = bp_path;
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (base.empty() || base == "-") return "D" + board;
  return base + "/D" + board;
}

struct SolutionGuard {
  Solution* ptr = nullptr;
  ~SolutionGuard() {
    if (ptr) gs_api_solution_release(ptr);
  }
};

struct StoreGuard {
  Store* ptr = nullptr;
  ~StoreGuard() {
    if (ptr) gs_api_store_release(ptr);
  }
};

}  // namespace

struct FlopSetJob::Impl {
  std::atomic<int32_t> rc{1};

  FlopSetRequest req;
  nlohmann::json base_spot_json;  // unwrapped gs.spot/2 object in postflop spot mode
  std::string manifest_path;

  mutable std::mutex mu;
  std::condition_variable cv;
  bool started = false;
  bool running = false;
  bool finished = false;
  bool cancelled = false;
  bool stop_requested = false;
  Status status;

  std::string family_key;
  int32_t current_index = -1;
  std::string current_board;
  Clock::time_point start_time{};
  double elapsed_s = 0.0;
  FlopSetItemVec items;

  Job* active_job = nullptr;  // borrowed pointer while worker owns it; guarded by mu
  std::thread worker;

  FlopSetProgress snapshot_locked() const {
    FlopSetProgress p;
    p.status = status;
    p.running = running;
    p.finished = finished;
    p.cancelled = cancelled;
    p.family_key = family_key;
    p.manifest_path = manifest_path;
    p.total = int32_t(items.size());
    p.done = 0;
    p.failed = 0;
    p.skipped = 0;
    for (const auto& it : items) {
      switch (it.state) {
        case FlopItemState::kDone: ++p.done; break;
        case FlopItemState::kFailed: ++p.failed; break;
        case FlopItemState::kSkipped: ++p.skipped; break;
        case FlopItemState::kPending:
        case FlopItemState::kRunning: break;
      }
    }
    p.current_index = current_index;
    p.current_board = current_board;
    if (running) {
      p.elapsed_s = std::chrono::duration<double>(Clock::now() - start_time).count();
    } else {
      p.elapsed_s = elapsed_s;
    }
    p.items = items;
    return p;
  }

  bool is_stop_requested() const noexcept {
    std::lock_guard<std::mutex> lk(mu);
    return stop_requested;
  }

  bool write_manifest(bool mark_finished = false) const noexcept {
    try {
      FlopSetProgress snap;
      {
        std::lock_guard<std::mutex> lk(mu);
        snap = snapshot_locked();
        if (mark_finished) {
          snap.running = false;
          snap.finished = true;
        }
      }

      nlohmann::json j = nlohmann::json::object();
      j["schema"] = "gs.flopset/1";
      j["family_key"] = snap.family_key;
      j["subset_id"] = req.subset_id;
      j["engine_id"] = req.engine_id;
      j["engine_options"] = nlohmann::json{
          {"engine_id", req.engine_options.engine_id},
          {"threads", req.engine_options.threads},
          {"perf", perf_name(req.engine_options.perf)},
          {"engine_json", req.engine_options.engine_json},
      };
      j["save_mode"] = save_mode_name(req.save_mode);
      if (!req.spot_json.empty()) j["spot_json"] = req.spot_json;
      if (!req.blueprint_file.empty()) {
        j["blueprint_file"] = req.blueprint_file;
        j["blueprint_path"] = req.blueprint_path;
        if (!req.blueprint_tree_json.empty()) j["blueprint_tree_json"] = req.blueprint_tree_json;
      }
      if (!req.library_root.empty()) j["library_root"] = req.library_root;
      j["targets"] = nlohmann::json{
          {"target_metric", req.targets.target_metric},
          {"max_iterations", req.targets.max_iterations},
          {"max_seconds", req.targets.max_seconds},
          {"target_seat", req.targets.target_seat},
      };
      j["finished"] = snap.finished && !snap.cancelled && snap.status.ok();
      j["cancelled"] = snap.cancelled;
      j["elapsed_s"] = snap.elapsed_s;

      int32_t manifest_done = 0;
      int32_t manifest_failed = 0;
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& it : snap.items) {
        const char* st_str = item_state_name(it.state, /*for_manifest=*/true);
        if (it.state == FlopItemState::kDone || it.state == FlopItemState::kSkipped) ++manifest_done;
        if (it.state == FlopItemState::kFailed) ++manifest_failed;
        arr.push_back(nlohmann::json{
            {"index", it.index},
            {"board", it.board},
            {"weight", it.weight},
            {"spot_key", it.spot_key},
            {"file", it.file},
            {"state", st_str},
            {"iterations", it.iterations},
            {"exploitability_pct", it.exploitability_pct},
            {"wall_s", it.wall_s},
            {"error", it.error},
        });
      }
      j["total"] = snap.total;
      j["done"] = manifest_done;
      j["failed"] = manifest_failed;
      j["skipped"] = 0;
      j["items"] = std::move(arr);

      static std::atomic<uint64_t> tmp_seq{0};
      const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
      const std::filesystem::path dst(manifest_path);
      const std::filesystem::path tmp(manifest_path + ".tmp." + std::to_string(current_pid()) + "." +
                                      std::to_string(seq));
      {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        const std::string body = j.dump(2) + "\n";
        ofs.write(body.data(), std::streamsize(body.size()));
        ofs.flush();
        if (!ofs) {
          ofs.close();
          std::error_code rm_ec;
          std::filesystem::remove(tmp, rm_ec);
          return false;
        }
      }
      std::error_code ec;
      std::filesystem::rename(tmp, dst, ec);
      if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        return false;
      }
      return true;
    } catch (...) {
      return false;
    }
  }

  struct ActiveJobGuard {
    Impl* owner = nullptr;
    Job* ptr = nullptr;
    ~ActiveJobGuard() {
      if (owner) {
        std::lock_guard<std::mutex> lk(owner->mu);
        if (owner->active_job == ptr) owner->active_job = nullptr;
      }
      if (ptr) {
        ptr->close();
        gs_api_job_release(ptr);
      }
    }
  };

  void run_worker() noexcept;
};

void FlopSetJob::Impl::run_worker() noexcept {
  Impl* impl = this;
  bool entered_loop = false;
  auto finalize = [&](Code code, const char* msg, const char* loc, bool should_write_manifest) noexcept {
    try {
      {
        std::lock_guard<std::mutex> lk(impl->mu);
        if (code != Code::kOk && impl->status.ok()) {
          set_status_safe(impl->status, code, msg, loc);
        }
        impl->current_index = -1;
        impl->current_board.clear();
        impl->elapsed_s = std::chrono::duration<double>(Clock::now() - impl->start_time).count();
      }
      if (should_write_manifest) {
        if (!impl->write_manifest(/*mark_finished=*/true)) {
          std::lock_guard<std::mutex> lk(impl->mu);
          if (impl->status.ok()) {
            set_status_safe(impl->status, Code::kIo, "failed to write flopset manifest", "manifest");
          }
        }
      }
      {
        std::lock_guard<std::mutex> lk(impl->mu);
        impl->running = false;
        impl->finished = true;
      }
      impl->cv.notify_all();
    } catch (...) {
      std::lock_guard<std::mutex> lk(impl->mu);
      if (code != Code::kOk && impl->status.ok()) {
        set_status_safe(impl->status, code, msg, loc);
      }
      impl->running = false;
      impl->finished = true;
      impl->cv.notify_all();
    }
  };

  try {
    std::error_code ec;
    std::filesystem::create_directories(impl->req.out_dir, ec);
    if (ec) {
      const std::string err_msg = "failed to create out_dir: " + ec.message();
      finalize(Code::kIo, err_msg.c_str(), "out_dir", /*should_write_manifest=*/false);
      return;
    }

    SolutionGuard bp;
    if (!impl->req.blueprint_file.empty()) {
      Status bp_st;
      bp.ptr = solution_open(impl->req.blueprint_file, kLoadBrowseOnly, bp_st);
      if (!bp.ptr || !bp_st.ok()) {
        if (!bp_st.ok()) {
          finalize(bp_st.code, bp_st.message.c_str(), bp_st.location.c_str(), /*should_write_manifest=*/false);
        } else {
          finalize(Code::kIo, "failed to open blueprint file", "blueprint_file", /*should_write_manifest=*/false);
        }
        return;
      }
    }

    StoreGuard store;
    if (!impl->req.library_root.empty()) {
      Status st_err;
      store.ptr = store_open(impl->req.library_root, st_err);
      if (!store.ptr || !st_err.ok()) {
        if (!st_err.ok()) {
          finalize(st_err.code, st_err.message.c_str(), st_err.location.c_str(), /*should_write_manifest=*/false);
        } else {
          finalize(Code::kIo, "failed to open library_root store", "library_root", /*should_write_manifest=*/false);
        }
        return;
      }
    }

    entered_loop = true;
    const size_t total = impl->items.size();

    for (size_t i = 0; i < total; ++i) {
      std::string board;
      std::string out_file;
      bool already_done = false;
      {
        std::lock_guard<std::mutex> lk(impl->mu);
        if (impl->stop_requested) {
          impl->cancelled = true;
          break;
        }
        if (impl->items[i].state == FlopItemState::kSkipped || impl->items[i].state == FlopItemState::kDone) {
          already_done = true;
          out_file = impl->items[i].file;
        } else {
          impl->items[i].state = FlopItemState::kRunning;
          impl->items[i].error.clear();
          impl->current_index = int32_t(i);
          impl->current_board = impl->items[i].board;
          board = impl->items[i].board;
          out_file = impl->items[i].file;
        }
      }
      if (already_done) {
        if (store.ptr && !out_file.empty()) {
          (void)store.ptr->add_file(out_file);
        }
        continue;
      }

      const auto flop_start = Clock::now();
      auto fail_item = [&](const std::string& msg) {
        const double wall_s = std::chrono::duration<double>(Clock::now() - flop_start).count();
        {
          std::lock_guard<std::mutex> lk(impl->mu);
          impl->items[i].state = FlopItemState::kFailed;
          impl->items[i].wall_s = wall_s;
          impl->items[i].error = msg;
        }
        impl->write_manifest();
      };

      std::string flop_spot_json;
      std::string spot_key;
      std::string engine_id;
      std::string derived_from_json;

      if (!impl->req.spot_json.empty()) {
        nlohmann::json spot_obj = impl->base_spot_json;
        if (!spot_obj.contains("start") || !spot_obj["start"].is_object()) {
          spot_obj["start"] = nlohmann::json::object();
        }
        spot_obj["start"]["street"] = "flop";
        spot_obj["start"]["board"] = board;
        flop_spot_json = spot_obj.dump();

        const SpotCheck chk = check_spot(flop_spot_json);
        if (!chk.status.ok()) {
          fail_item(chk.status.message.empty() ? "invalid flop spot" : chk.status.message);
          continue;
        }
        spot_key = chk.spot_key;
        engine_id = !impl->req.engine_id.empty() ? impl->req.engine_id : auto_engine_for_spot(spot_obj);
      } else {
        const std::string proj_path = build_blueprint_proj_path(impl->req.blueprint_path, board);
        const Projection proj = bp.ptr->project(ProjectQuery{proj_path, impl->req.blueprint_tree_json});
        if (!proj.status.ok()) {
          fail_item(proj.status.message.empty() ? "blueprint projection failed" : proj.status.message);
          continue;
        }
        flop_spot_json = proj.spot_json;
        spot_key = proj.spot_key;
        derived_from_json = proj.derived_from_json;
        if (!impl->req.engine_id.empty()) {
          engine_id = impl->req.engine_id;
        } else if (proj.seats.size() == 3) {
          engine_id = "mw3_postflop";
        } else {
          engine_id = "hu_postflop";
        }
      }

      if (impl->is_stop_requested()) {
        {
          std::lock_guard<std::mutex> lk(impl->mu);
          impl->items[i].state = FlopItemState::kPending;
          impl->cancelled = true;
        }
        impl->write_manifest();
        break;
      }

      Status jst;
      ActiveJobGuard jg;
      jg.owner = impl;
      jg.ptr = job_create(engine_id, jst);
      if (!jg.ptr || !jst.ok()) {
        fail_item(jst.message.empty() ? ("job_create failed for " + engine_id) : jst.message);
        continue;
      }

      {
        std::lock_guard<std::mutex> lk(impl->mu);
        if (impl->stop_requested) {
          impl->items[i].state = FlopItemState::kPending;
          impl->cancelled = true;
          break;
        }
        impl->active_job = jg.ptr;
      }

      EngineOptions eo = impl->req.engine_options;
      eo.engine_id = engine_id;
      {
        const bool need_sanitize = (engine_id == "mw3_postflop" || engine_id == "hu_postflop_omaha");
        const bool need_derived_from =
            !derived_from_json.empty() && (engine_id == "hu_postflop" || engine_id == "mw3_postflop");
        if (need_sanitize || need_derived_from) {
          nlohmann::json ej = nlohmann::json::object();
          bool parse_ok = true;
          if (!eo.engine_json.empty()) {
            auto parsed = nlohmann::json::parse(eo.engine_json, nullptr, false);
            if (parsed.is_object()) {
              ej = std::move(parsed);
            } else {
              parse_ok = false;
            }
          }
          if (parse_ok) {
            if (engine_id == "mw3_postflop") {
              ej.erase("backend");
            } else if (engine_id == "hu_postflop_omaha") {
              ej.erase("backend");
              ej.erase("isomorphism");
            }
            if (need_derived_from) {
              const auto df = nlohmann::json::parse(derived_from_json, nullptr, false);
              if (!df.is_discarded() && df.is_object()) {
                ej["derived_from"] = df;
              }
            }
            eo.engine_json = ej.empty() ? std::string() : ej.dump();
          }
        }
      }

      const Status bst = jg.ptr->build(flop_spot_json, eo);
      if (!bst.ok()) {
        fail_item(bst.message.empty() ? "job build command failed" : bst.message);
        continue;
      }

      uint64_t seq = 0;
      Progress pr = jg.ptr->progress(UINT64_MAX);
      seq = pr.seq;

      bool cancelled_in_build = false;
      while (pr.state == JobState::kEmpty || pr.state == JobState::kBuilding) {
        if (impl->is_stop_requested()) {
          cancelled_in_build = true;
          break;
        }
        pr = jg.ptr->wait_progress(seq, 100, UINT64_MAX);
        seq = pr.seq;
      }

      if (cancelled_in_build || (impl->is_stop_requested() && pr.state != JobState::kReady)) {
        {
          std::lock_guard<std::mutex> lk(impl->mu);
          impl->items[i].state = FlopItemState::kPending;
          impl->cancelled = true;
        }
        impl->write_manifest();
        break;
      }

      if (pr.state == JobState::kFailed || pr.state != JobState::kReady) {
        fail_item(pr.error.message.empty() ? "job build failed" : pr.error.message);
        continue;
      }

      if (impl->is_stop_requested()) {
        {
          std::lock_guard<std::mutex> lk(impl->mu);
          impl->items[i].state = FlopItemState::kPending;
          impl->cancelled = true;
        }
        impl->write_manifest();
        break;
      }

      const Status gst = jg.ptr->go(impl->req.targets);
      if (!gst.ok()) {
        fail_item(gst.message.empty() ? "job go command failed" : gst.message);
        continue;
      }

      bool sent_stop = false;
      pr = jg.ptr->progress(UINT64_MAX);
      seq = pr.seq;
      while (!is_job_terminal(pr.state)) {
        if (impl->is_stop_requested() && !sent_stop) {
          jg.ptr->stop();
          sent_stop = true;
        }
        pr = jg.ptr->wait_progress(seq, 100, UINT64_MAX);
        seq = pr.seq;
      }

      if (pr.state == JobState::kFailed || pr.state == JobState::kClosed) {
        fail_item(pr.error.message.empty() ? "solve failed" : pr.error.message);
        continue;
      }

      if (pr.state == JobState::kStopped && impl->is_stop_requested()) {
        {
          std::lock_guard<std::mutex> lk(impl->mu);
          impl->items[i].state = FlopItemState::kPending;
          impl->cancelled = true;
        }
        impl->write_manifest();
        break;
      }

      if (pr.state != JobState::kFinished) {
        fail_item("solve stopped early: " + (pr.stop_reason.empty() ? std::string("unknown") : pr.stop_reason));
        continue;
      }

      const SaveResult sr = jg.ptr->save(out_file, impl->req.save_mode);
      if (!sr.status.ok()) {
        fail_item(sr.status.message.empty() ? "save failed" : sr.status.message);
        continue;
      }

      if (store.ptr) {
        (void)store.ptr->add_file(out_file);
      }

      const double wall_s = std::chrono::duration<double>(Clock::now() - flop_start).count();
      const double expl_pct = extract_exploitability_pct(pr.metrics);
      {
        std::lock_guard<std::mutex> lk(impl->mu);
        auto& item = impl->items[i];
        item.spot_key = spot_key;
        item.iterations = pr.iteration;
        item.exploitability_pct = expl_pct;
        item.wall_s = wall_s;
        item.error.clear();
        item.state = FlopItemState::kDone;
      }
      impl->write_manifest();
    }

    finalize(Code::kOk, "", "", /*should_write_manifest=*/true);
  } catch (const std::bad_alloc&) {
    finalize(Code::kOutOfMemory, "out of memory", "", entered_loop);
  } catch (const std::exception& e) {
    finalize(Code::kInternal, e.what(), "", entered_loop);
  } catch (...) {
    finalize(Code::kInternal, "flopset worker failed", "", entered_loop);
  }
}

// ---------------------------------------------------------------------------------------------------------
// Flop subset preset facade
// ---------------------------------------------------------------------------------------------------------
FlopSubsetPresetVec flop_subset_presets() noexcept {
  try {
    return practice::build_flop_subset_presets();
  } catch (...) {
    return {};
  }
}

FlopSubsetPreset flop_subset_preset(const std::string& id, Status& out) noexcept {
  out = {};
  FlopSubsetPreset err;
  try {
    return practice::get_flop_subset_preset(id, out);
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
    set_status_safe(err.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
    set_status_safe(err.status, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "flop_subset_preset failed");
    set_status_safe(err.status, Code::kInternal, "flop_subset_preset failed");
  }
  return err;
}

// ---------------------------------------------------------------------------------------------------------
// FlopSetJob lifecycle & methods
// ---------------------------------------------------------------------------------------------------------
FlopSetJob::FlopSetJob() noexcept : impl_(nullptr) {}

FlopSetJob::~FlopSetJob() {
  if (!impl_) return;
  (void)stop();
  if (impl_->worker.joinable() && impl_->worker.get_id() != std::this_thread::get_id()) {
    impl_->worker.join();
  }
  delete impl_;
  impl_ = nullptr;
}

FlopSetJob* flopset_create(const FlopSetRequest& req, Status& out) noexcept {
  out = {};
  try {
    const bool has_spot = !req.spot_json.empty();
    const bool has_bp = !req.blueprint_file.empty();
    if (!has_spot && !has_bp) {
      set_status_safe(out, Code::kInvalidArgument, "either spot_json or blueprint_file must be provided");
      return nullptr;
    }
    if (has_spot && has_bp) {
      set_status_safe(out, Code::kInvalidArgument, "spot_json and blueprint_file are mutually exclusive");
      return nullptr;
    }
    if (has_bp && req.blueprint_path.empty()) {
      set_status_safe(out, Code::kInvalidArgument, "blueprint_path is required when blueprint_file is set",
                      "blueprint_path");
      return nullptr;
    }
    if (req.out_dir.empty()) {
      set_status_safe(out, Code::kInvalidArgument, "out_dir is required", "out_dir");
      return nullptr;
    }

    Targets targets = req.targets;
    if (!std::isfinite(targets.target_metric) || targets.target_metric < 0.0) {
      set_status_safe(out, Code::kInvalidArgument, "targets.target_metric must be finite and >= 0",
                      "targets.target_metric");
      return nullptr;
    }
    if (!std::isfinite(targets.max_seconds) || targets.max_seconds < 0.0) {
      set_status_safe(out, Code::kInvalidArgument, "targets.max_seconds must be finite and >= 0",
                      "targets.max_seconds");
      return nullptr;
    }
    if (targets.target_metric <= 0.0 && targets.max_iterations == 0 && targets.max_seconds <= 0.0) {
      targets.target_metric = 0.5;
    }

    // Resolve flop list.
    FlopSubsetEntryVec resolved_flops;
    if (req.subset_id == "custom") {
      if (req.custom_flops.empty()) {
        set_status_safe(out, Code::kInvalidArgument, "custom_flops must be non-empty when subset_id is \"custom\"",
                        "custom_flops");
        return nullptr;
      }
      resolved_flops.reserve(req.custom_flops.size());
      std::set<std::string> seen_boards;
      bool any_positive_weight = false;
      bool any_zero_weight = false;
      double weight_sum = 0.0;
      for (size_t idx = 0; idx < req.custom_flops.size(); ++idx) {
        const auto& ce = req.custom_flops[idx];
        const auto parsed = gs::parse_cards(ce.board);
        if (!parsed || parsed->size() != 3) {
          set_status_safe(out, Code::kInvalidArgument,
                          "custom flop \"" + ce.board + "\" must be 3 valid cards (e.g. \"AsKd7c\")",
                          "custom_flops/" + std::to_string(idx));
          return nullptr;
        }
        std::vector<Card> cards = *parsed;
        if (cards[0] >= kNumCards || cards[1] >= kNumCards || cards[2] >= kNumCards || cards[0] == cards[1] ||
            cards[0] == cards[2] || cards[1] == cards[2]) {
          set_status_safe(out, Code::kInvalidArgument,
                          "custom flop \"" + ce.board + "\" must have 3 distinct valid cards",
                          "custom_flops/" + std::to_string(idx));
          return nullptr;
        }
        if (!std::isfinite(ce.weight) || ce.weight < 0.0) {
          set_status_safe(out, Code::kInvalidArgument, "custom flop weight must be finite and >= 0",
                          "custom_flops/" + std::to_string(idx));
          return nullptr;
        }
        if (ce.weight > 0.0) {
          any_positive_weight = true;
          weight_sum += ce.weight;
        } else {
          any_zero_weight = true;
        }

        std::sort(cards.begin(), cards.end(), std::greater<Card>{});
        std::string norm_board;
        norm_board.reserve(6);
        norm_board += card_string(cards[0]);
        norm_board += card_string(cards[1]);
        norm_board += card_string(cards[2]);
        if (!seen_boards.insert(norm_board).second) {
          set_status_safe(out, Code::kInvalidArgument, "duplicate custom flop \"" + norm_board + "\"",
                          "custom_flops/" + std::to_string(idx));
          return nullptr;
        }
        FlopSubsetEntry e;
        e.board = std::move(norm_board);
        e.flop_index = ce.flop_index;
        e.weight = ce.weight;
        resolved_flops.push_back(std::move(e));
      }
      if (any_positive_weight && any_zero_weight) {
        set_status_safe(out, Code::kInvalidArgument, "custom_flops cannot mix positive and non-positive weights",
                        "custom_flops");
        return nullptr;
      }
      if (!any_positive_weight) {
        const double uniform_w = 1.0 / double(resolved_flops.size());
        for (auto& e : resolved_flops) e.weight = uniform_w;
      } else {
        if (!std::isfinite(weight_sum) || weight_sum <= 0.0) {
          set_status_safe(out, Code::kInvalidArgument, "custom_flops weight sum must be finite and > 0",
                          "custom_flops");
          return nullptr;
        }
        for (auto& e : resolved_flops) e.weight /= weight_sum;
      }
    } else {
      Status pst;
      FlopSubsetPreset preset = practice::get_flop_subset_preset(req.subset_id, pst);
      if (!pst.ok()) {
        out = std::move(pst);
        return nullptr;
      }
      resolved_flops = std::move(preset.flops);
    }

    if (resolved_flops.empty()) {
      set_status_safe(out, Code::kInvalidArgument, "resolved flop subset is empty", "subset_id");
      return nullptr;
    }

    auto impl = std::make_unique<FlopSetJob::Impl>();
    impl->req = req;
    impl->req.targets = targets;
    impl->manifest_path = (std::filesystem::path(req.out_dir) / "flopset.json").string();

    if (has_spot) {
      nlohmann::json root = nlohmann::json::parse(req.spot_json, nullptr, false);
      if (root.is_discarded() || !root.is_object()) {
        set_status_safe(out, Code::kParseError, "spot_json is not a valid JSON object", "spot_json");
        return nullptr;
      }
      if (root.contains("schema") && root["schema"].is_string() && root["schema"].get<std::string>() == "gs.spotdoc/2") {
        if (!root.contains("spot") || !root["spot"].is_object()) {
          set_status_safe(out, Code::kInvalidArgument, "gs.spotdoc/2 document missing \"spot\" object", "/spot");
          return nullptr;
        }
        impl->base_spot_json = root["spot"];
      } else {
        impl->base_spot_json = std::move(root);
      }

      if (impl->base_spot_json.contains("start") && impl->base_spot_json["start"].is_object() &&
          impl->base_spot_json["start"].contains("street")) {
        const auto& st_val = impl->base_spot_json["start"]["street"];
        if (!st_val.is_string() || st_val.get<std::string>() != "flop") {
          set_status_safe(out, Code::kInvalidArgument,
                          "spot_json must have start.street \"flop\" (use blueprint_file for preflop blueprints)",
                          "/start/street");
          return nullptr;
        }
      }

      Status fk_st;
      std::string fk = spot_family_key(req.spot_json, fk_st);
      if (!fk_st.ok()) {
        nlohmann::json probe_spot = impl->base_spot_json;
        if (!probe_spot.contains("start") || !probe_spot["start"].is_object()) {
          probe_spot["start"] = nlohmann::json::object();
        }
        probe_spot["start"]["street"] = "flop";
        probe_spot["start"]["board"] = resolved_flops[0].board;
        fk = spot_family_key(probe_spot.dump(), fk_st);
      }
      if (!fk_st.ok()) {
        out = std::move(fk_st);
        return nullptr;
      }
      impl->family_key = std::move(fk);
    } else {
      const SolutionProbe pr = probe_solution(req.blueprint_file);
      if (!pr.status.ok()) {
        out = pr.status;
        return nullptr;
      }
      const std::string seed = pr.header_json + "\n" + req.blueprint_path + "\n" + req.blueprint_tree_json;
      impl->family_key = "3f:" + gs::spot::sha256_hex(seed).substr(0, 32);
    }

    // Build item list.
    const std::filesystem::path out_dir_path(req.out_dir);
    impl->items.reserve(resolved_flops.size());
    for (size_t i = 0; i < resolved_flops.size(); ++i) {
      FlopSetItem item;
      item.index = int32_t(i);
      item.board = resolved_flops[i].board;
      item.weight = resolved_flops[i].weight;
      item.file = (out_dir_path / (item.board + ".isol")).string();
      item.state = FlopItemState::kPending;
      impl->items.push_back(std::move(item));
    }

    // Resume from prior manifest if requested and present.
    if (req.resume) {
      std::error_code exists_ec;
      const bool manifest_exists = std::filesystem::exists(impl->manifest_path, exists_ec);
      if (exists_ec) {
        set_status_safe(out, Code::kIo, "failed to inspect existing flopset manifest: " + exists_ec.message(),
                        "out_dir");
        return nullptr;
      }
      if (manifest_exists) {
        FlopSetProgress prior;
        std::string prior_save_mode_str;
        load_manifest_internal(impl->manifest_path, prior, &prior_save_mode_str);
        if (!prior.status.ok()) {
          out = prior.status;
          return nullptr;
        }
        if (prior.family_key != impl->family_key) {
          set_status_safe(
              out, Code::kInvalidArgument,
              "existing flopset manifest in \"" + req.out_dir +
                  "\" belongs to a different spot/family (pass --no-resume to overwrite or choose a different -o directory)",
              "out_dir");
          return nullptr;
        }
        SaveMode prior_save_mode = req.save_mode;
        if (prior_save_mode_str.empty() || !parse_save_mode_str(prior_save_mode_str, prior_save_mode) ||
            prior_save_mode != req.save_mode) {
          set_status_safe(
              out, Code::kInvalidArgument,
              "existing flopset manifest in \"" + req.out_dir + "\" uses save_mode \"" +
                  (prior_save_mode_str.empty() ? std::string("<missing>") : prior_save_mode_str) +
                  "\" instead of \"" + save_mode_name(req.save_mode) +
                  "\" (pass --no-resume to overwrite or choose a different -o directory)",
              "save_mode");
          return nullptr;
        }

        std::unordered_map<std::string, const FlopSetItem*> done_by_board;
        done_by_board.reserve(prior.items.size());
        for (const auto& pit : prior.items) {
          if (pit.state == FlopItemState::kDone || pit.state == FlopItemState::kSkipped) {
            done_by_board[pit.board] = &pit;
          }
        }
        for (auto& item : impl->items) {
          const auto found = done_by_board.find(item.board);
          if (found == done_by_board.end()) continue;
          std::error_code ec;
          const bool exists = std::filesystem::is_regular_file(item.file, ec) && !ec;
          const uintmax_t sz = exists ? std::filesystem::file_size(item.file, ec) : 0;
          if (exists && !ec && sz > 0) {
            item.state = FlopItemState::kSkipped;
            item.spot_key = found->second->spot_key;
            item.iterations = found->second->iterations;
            item.exploitability_pct = found->second->exploitability_pct;
            item.wall_s = found->second->wall_s;
            item.error.clear();
          }
        }
      }
    }

    FlopSetJob* job = new FlopSetJob();
    job->impl_ = impl.release();
    return job;
  } catch (const std::bad_alloc&) {
    set_status_safe(out, Code::kOutOfMemory, "out of memory");
  } catch (const std::invalid_argument& e) {
    set_status_safe(out, Code::kInvalidArgument, e.what());
  } catch (const std::exception& e) {
    set_status_safe(out, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(out, Code::kInternal, "flopset_create failed");
  }
  return nullptr;
}

Status FlopSetJob::start() noexcept {
  Status st;
  if (!impl_) {
    set_status_safe(st, Code::kInvalidArgument, "flopset job is null");
    return st;
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->running) {
      set_status_safe(st, Code::kBusy, "flopset job is already running");
      return st;
    }
    if (impl_->started) {
      set_status_safe(st, Code::kBusy, "flopset job has already been started");
      return st;
    }
    impl_->started = true;
    impl_->running = true;
    impl_->finished = false;
    impl_->start_time = Clock::now();
    try {
      impl_->worker = std::thread([impl = impl_]() { impl->run_worker(); });
    } catch (const std::exception& e) {
      impl_->started = false;
      impl_->running = false;
      impl_->cv.notify_all();
      set_status_safe(st, Code::kInternal, std::string("failed to start flopset worker: ") + e.what());
      return st;
    } catch (...) {
      impl_->started = false;
      impl_->running = false;
      impl_->cv.notify_all();
      set_status_safe(st, Code::kInternal, "failed to start flopset worker");
      return st;
    }
    return st;
  } catch (const std::bad_alloc&) {
    set_status_safe(st, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(st, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(st, Code::kInternal, "flopset start failed");
  }
  return st;
}

Status FlopSetJob::stop() noexcept {
  Status st;
  if (!impl_) return st;
  try {
    Job* to_stop = nullptr;
    {
      std::lock_guard<std::mutex> lk(impl_->mu);
      impl_->stop_requested = true;
      if (impl_->active_job) {
        to_stop = impl_->active_job;
        gs_api_job_retain(to_stop);
      }
    }
    if (to_stop) {
      (void)to_stop->stop();
      gs_api_job_release(to_stop);
    }
    return st;
  } catch (const std::bad_alloc&) {
    set_status_safe(st, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(st, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(st, Code::kInternal, "flopset stop failed");
  }
  return st;
}

FlopSetProgress FlopSetJob::progress() const noexcept {
  FlopSetProgress p;
  if (!impl_) {
    set_status_safe(p.status, Code::kInvalidArgument, "flopset job is null");
    return p;
  }
  try {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->snapshot_locked();
  } catch (const std::bad_alloc&) {
    set_status_safe(p.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(p.status, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(p.status, Code::kInternal, "flopset progress failed");
  }
  return p;
}

FlopSetProgress FlopSetJob::wait() noexcept {
  FlopSetProgress p;
  if (!impl_) {
    set_status_safe(p.status, Code::kInvalidArgument, "flopset job is null");
    return p;
  }
  try {
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (impl_->started) {
      impl_->cv.wait(lk, [&] { return !impl_->started || (!impl_->running && impl_->finished); });
    }
    return impl_->snapshot_locked();
  } catch (const std::bad_alloc&) {
    set_status_safe(p.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(p.status, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(p.status, Code::kInternal, "flopset wait failed");
  }
  return p;
}

namespace {

void load_manifest_internal(const std::string& manifest_or_dir, FlopSetProgress& p,
                            std::string* save_mode_out) noexcept {
  p = {};
  if (save_mode_out) save_mode_out->clear();
  if (manifest_or_dir.empty()) {
    set_status_safe(p.status, Code::kInvalidArgument, "manifest path is empty");
    return;
  }
  try {
    std::filesystem::path path(manifest_or_dir);
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec) && !ec) {
      path /= "flopset.json";
    }
    if (!std::filesystem::exists(path, ec) || ec) {
      set_status_safe(p.status, Code::kNotFound, "flopset manifest not found: " + path.string());
      return;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
      set_status_safe(p.status, Code::kIo, "failed to open flopset manifest: " + path.string());
      return;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    if (ifs.bad()) {
      set_status_safe(p.status, Code::kIo, "failed to read flopset manifest: " + path.string());
      return;
    }

    const nlohmann::json j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
      set_status_safe(p.status, Code::kFormat, "flopset manifest is not a valid JSON object");
      return;
    }
    if (!j.contains("schema") || !j["schema"].is_string() || j["schema"].get<std::string>() != "gs.flopset/1") {
      set_status_safe(p.status, Code::kFormat, "unsupported flopset manifest schema (expected \"gs.flopset/1\")");
      return;
    }
    if (!j.contains("items") || !j["items"].is_array()) {
      set_status_safe(p.status, Code::kFormat, "flopset manifest missing \"items\" array");
      return;
    }

    if (save_mode_out && j.contains("save_mode") && j["save_mode"].is_string()) {
      *save_mode_out = j["save_mode"].get<std::string>();
    }

    p.manifest_path = path.string();
    p.family_key = j.contains("family_key") && j["family_key"].is_string() ? j["family_key"].get<std::string>() : "";
    p.running = false;
    p.finished = j.contains("finished") && j["finished"].is_boolean() ? j["finished"].get<bool>() : false;
    p.cancelled = j.contains("cancelled") && j["cancelled"].is_boolean() ? j["cancelled"].get<bool>() : false;
    p.elapsed_s = j.contains("elapsed_s") && j["elapsed_s"].is_number() ? j["elapsed_s"].get<double>() : 0.0;
    p.current_index = -1;

    const auto& items_json = j["items"];
    p.items.reserve(items_json.size());
    for (size_t idx = 0; idx < items_json.size(); ++idx) {
      const auto& ij = items_json[idx];
      if (!ij.is_object()) {
        set_status_safe(p.status, Code::kFormat, "flopset manifest item is not a JSON object");
        return;
      }
      FlopSetItem item;
      int32_t parsed_index = int32_t(idx);
      if (ij.contains("index") && json_to_i32(ij["index"], parsed_index) && parsed_index >= 0) {
        item.index = parsed_index;
      } else {
        item.index = int32_t(idx);
      }
      item.board = ij.contains("board") && ij["board"].is_string() ? ij["board"].get<std::string>() : "";
      item.weight = ij.contains("weight") && ij["weight"].is_number() ? ij["weight"].get<double>() : 0.0;
      item.spot_key = ij.contains("spot_key") && ij["spot_key"].is_string() ? ij["spot_key"].get<std::string>() : "";
      item.file = ij.contains("file") && ij["file"].is_string() ? ij["file"].get<std::string>() : "";
      const std::string st_str =
          ij.contains("state") && ij["state"].is_string() ? ij["state"].get<std::string>() : "pending";
      FlopItemState parsed_state = FlopItemState::kPending;
      if (!parse_item_state(st_str, parsed_state)) {
        set_status_safe(p.status, Code::kFormat, "invalid flopset item state \"" + st_str + "\"");
        return;
      }
      item.state = parsed_state;
      uint32_t parsed_iters = 0u;
      if (ij.contains("iterations") && json_to_u32(ij["iterations"], parsed_iters)) {
        item.iterations = parsed_iters;
      } else {
        item.iterations = 0u;
      }
      item.exploitability_pct = ij.contains("exploitability_pct") && ij["exploitability_pct"].is_number()
                                    ? ij["exploitability_pct"].get<double>()
                                    : -1.0;
      item.wall_s = ij.contains("wall_s") && ij["wall_s"].is_number() ? ij["wall_s"].get<double>() : 0.0;
      item.error = ij.contains("error") && ij["error"].is_string() ? ij["error"].get<std::string>() : "";

      switch (item.state) {
        case FlopItemState::kDone: ++p.done; break;
        case FlopItemState::kFailed: ++p.failed; break;
        case FlopItemState::kSkipped: ++p.skipped; break;
        case FlopItemState::kPending:
        case FlopItemState::kRunning: break;
      }
      p.items.push_back(std::move(item));
    }
    p.total = int32_t(p.items.size());
  } catch (const std::bad_alloc&) {
    set_status_safe(p.status, Code::kOutOfMemory, "out of memory");
  } catch (const std::exception& e) {
    set_status_safe(p.status, Code::kInternal, e.what());
  } catch (...) {
    set_status_safe(p.status, Code::kInternal, "flopset_load_manifest failed");
  }
}

}  // namespace

FlopSetProgress flopset_load_manifest(const std::string& manifest_or_dir) noexcept {
  FlopSetProgress p;
  load_manifest_internal(manifest_or_dir, p, nullptr);
  return p;
}

}  // namespace gs::api

// ---------------------------------------------------------------------------------------------------------
// Retain / release (global scope, matching practice_api.cpp / facade.cpp)
// ---------------------------------------------------------------------------------------------------------
void gs_api_flopset_retain(gs::api::FlopSetJob* j) noexcept {
  if (j && j->impl_) j->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}

void gs_api_flopset_release(gs::api::FlopSetJob* j) noexcept {
  if (j && j->impl_ && j->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete j;
}
