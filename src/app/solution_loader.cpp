#include "app/solution_loader.hpp"

#include <nlohmann/json.hpp>
#include <utility>

#include "app/errors.hpp"
#include "gpusolver/api/threads.hpp"

namespace gs::app {

using gs::api::Code;
using nlohmann::json;

SolutionLoader::SolutionLoader() : task_(std::make_shared<Task>()) {}

SolutionLoader::~SolutionLoader() {
  abandon_save();
  if (!thread_.joinable()) return;
  {
    std::lock_guard lk(task_->mu);
    task_->abandoned = true;
    if (task_->opened) {  // finished but not polled
      gs_api_solution_release(task_->opened);
      task_->opened = nullptr;
    }
  }
  thread_.detach();
}

void SolutionLoader::abandon_save() {
  if (save_thread_.joinable()) save_thread_.detach();
  save_task_.reset();
}

void SolutionLoader::unload() {
  abandon_save();
  if (thread_.joinable()) {
    {
      std::lock_guard lk(task_->mu);
      task_->abandoned = true;
      if (task_->opened) {
        gs_api_solution_release(task_->opened);
        task_->opened = nullptr;
      }
    }
    thread_.detach();
    task_ = std::make_shared<Task>();
  }
  solution_.reset();
  phase_ = Phase::kIdle;
}

void SolutionLoader::finish_thread() {
  if (thread_.joinable()) thread_.join();  // the thread has stored its result: it is returning
}

gs::api::Status SolutionLoader::start(const std::filesystem::path& file,
                                      std::optional<gs::api::SolutionProbe> probed, std::string abstraction_file) {
  if (busy()) return {Code::kBusy, "a solution is already opening", ""};
  finish_thread();
  file_ = file;
  abstraction_file_ = std::move(abstraction_file);
  probe_ = {};
  solution_.reset();
  error_ = {};
  task_ = std::make_shared<Task>();
  if (probed) {
    probe_ = std::move(*probed);
    after_probe();
    announce_ = true;  // the next poll() reports this phase (failure, confirmation, opening) to the window
    return {};
  }
  phase_ = Phase::kProbing;
  thread_ = std::thread([task = task_, path = file.string()] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::SolutionProbe p = gs::api::probe_solution(path);
    {
      std::lock_guard lk(task->mu);
      task->probe = std::move(p);
    }
    task->done.store(1, std::memory_order_release);
  });
  return {};
}

void SolutionLoader::run_open() {
  finish_thread();
  task_->done.store(0);
  phase_ = Phase::kOpening;
  gs::api::OpenOptions oo;
  oo.load_mode = gs::api::kLoadBrowseOnly;
  oo.abstraction_file = abstraction_file_;
  thread_ = std::thread([task = task_, path = file_.string(), oo] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::Status st;
    gs::api::Solution* s = gs::api::solution_open(path, oo, st);
    {
      std::lock_guard lk(task->mu);
      if (task->abandoned) {
        if (s) gs_api_solution_release(s);
      } else {
        task->opened = s;
        task->open_status = std::move(st);
      }
    }
    task->done.store(2, std::memory_order_release);
  });
}

void SolutionLoader::after_probe() {
  if (!probe_.status.ok()) {
    error_ = probe_.status;
    phase_ = Phase::kFailed;
  } else if (!effective_fits_ram()) {
    phase_ = Phase::kNeedsConfirmation;
  } else {
    run_open();
  }
}

void SolutionLoader::confirm_open() {
  if (phase_ == Phase::kNeedsConfirmation) run_open();
}

void SolutionLoader::cancel() {
  if (phase_ == Phase::kNeedsConfirmation) phase_ = Phase::kIdle;
}

bool SolutionLoader::poll() {
  const Phase before = phase_;
  const bool announced = std::exchange(announce_, false);
  const int d = task_->done.load(std::memory_order_acquire);
  if (phase_ == Phase::kProbing && d == 1) {
    finish_thread();
    {
      std::lock_guard lk(task_->mu);
      probe_ = std::move(task_->probe);
    }
    after_probe();
  } else if (phase_ == Phase::kOpening && d == 2) {
    finish_thread();
    gs::api::Solution* s = nullptr;
    {
      std::lock_guard lk(task_->mu);
      s = task_->opened;
      task_->opened = nullptr;
      error_ = task_->open_status;
    }
    if (s) {
      solution_ = adopt_solution(s);
      error_ = {};
      phase_ = Phase::kOpen;
    } else {
      if (error_.ok()) error_ = {Code::kInternal, "solution_open returned nothing", ""};
      phase_ = Phase::kFailed;
    }
  }
  return announced || phase_ != before;
}

gs::api::Status SolutionLoader::save_as(const std::filesystem::path& file, gs::api::SaveMode mode) {
  if (phase_ != Phase::kOpen || !solution_)
    return {Code::kInvalidArgument, "no opened solution to save", ""};
  if (saving()) return {Code::kBusy, "a save is already running", ""};
  SolutionRef sol = solution_;
  save_task_ = std::make_shared<SaveTask>();
  last_save_mode_ = mode;
  save_thread_ = std::thread([task = save_task_, sol = std::move(sol), path = file.string(), mode] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::SaveResult r = sol->save(path, mode);
    {
      std::lock_guard lk(task->mu);
      task->result = std::move(r);
    }
    task->done.store(true, std::memory_order_release);
  });
  return {};
}

SolutionLoader::SaveUpdate SolutionLoader::poll_save() {
  SaveUpdate u;
  if (!save_thread_.joinable() || !save_task_ || !save_task_->done.load(std::memory_order_acquire)) return u;
  save_thread_.join();
  gs::api::SaveResult r;
  {
    std::lock_guard lk(save_task_->mu);
    r = std::move(save_task_->result);
  }
  save_task_.reset();
  if (r.status.ok()) {
    u.saved = true;
    // Saving over the opened file may drop resumability (Full -> Standard, E7c) and writes a new
    // solution_id: refresh both probe flags and solution_id when overwriting `file_`.
    if (solution_) {
      const auto caps = solution_->capabilities();
      probe_.resumable = caps.resumable;
      if (!caps.resumable && probe_.save_mode == "full") probe_.save_mode = "standard";
    }
    auto same_path = [](const std::filesystem::path& a, const std::filesystem::path& b) {
      if (a.empty() || b.empty()) return false;
      std::error_code ec;
      if (std::filesystem::equivalent(a, b, ec) && !ec) return true;
      std::error_code ea, eb;
      const auto aa = std::filesystem::absolute(a, ea).lexically_normal();
      const auto bb = std::filesystem::absolute(b, eb).lexically_normal();
      return (ea ? a.lexically_normal() : aa) == (eb ? b.lexically_normal() : bb);
    };
    if (!r.solution_id.empty() && same_path(file_, r.file)) {
      probe_.solution_id = r.solution_id;
    }
  } else {
    error_ = r.status;
    u.failed = true;
  }
  last_save_ = std::move(r);
  return u;
}

bool SolutionLoader::resumable() const {
  if (solution_) return solution_->capabilities().resumable;
  return probe_.resumable;
}

uint32_t SolutionLoader::save_modes() const {
  if (solution_) return solution_->capabilities().save_modes;
  uint32_t mask = 1u << uint32_t(gs::api::SaveMode::kStandard);
  if (probe_.resumable) mask |= 1u << uint32_t(gs::api::SaveMode::kFull);
  return mask;
}

std::string SolutionLoader::solution_id() const {
  if (!probe_.solution_id.empty()) return probe_.solution_id;
  const json h = json::parse(probe_.header_json, nullptr, false);
  return h.is_object() ? h.value("solution_id", "") : std::string();
}

std::string SolutionLoader::spot_json() const {
  const json h = json::parse(probe_.header_json, nullptr, false);
  if (!h.is_object()) return {};
  const auto s = h.find("spot");
  return s != h.end() && s->is_object() ? s->dump() : std::string();
}

std::string SolutionLoader::status_text() const {
  switch (phase_) {
    case Phase::kIdle:
      return {};
    case Phase::kProbing:
      return "Reading " + file_.filename().string() + "...";
    case Phase::kNeedsConfirmation:
      return "Not enough free memory: opening needs " + NumberFormat::bytes(effective_bytes());
    case Phase::kOpening:
      return "Opening needs " + NumberFormat::bytes(effective_bytes());
    case Phase::kOpen:
      return {};
    case Phase::kFailed:
      return "Cannot open " + file_.filename().string() + ": " + describe(error_);
  }
  return {};
}

}  // namespace gs::app
