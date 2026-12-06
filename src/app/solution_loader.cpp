#include "app/solution_loader.hpp"

#include <nlohmann/json.hpp>

#include "app/errors.hpp"
#include "gpusolver/api/threads.hpp"

namespace gs::app {

using gs::api::Code;
using nlohmann::json;

SolutionLoader::SolutionLoader() : task_(std::make_shared<Task>()) {}

SolutionLoader::~SolutionLoader() {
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

void SolutionLoader::finish_thread() {
  if (thread_.joinable()) thread_.join();  // the thread has stored its result: it is returning
}

gs::api::Status SolutionLoader::start(const std::filesystem::path& file) {
  if (busy()) return {Code::kBusy, "a solution is already opening", ""};
  finish_thread();
  file_ = file;
  probe_ = {};
  solution_.reset();
  error_ = {};
  task_ = std::make_shared<Task>();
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
  thread_ = std::thread([task = task_, path = file_.string()] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::Status st;
    gs::api::Solution* s = gs::api::solution_open(path, 0, st);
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

void SolutionLoader::confirm_open() {
  if (phase_ == Phase::kNeedsConfirmation) run_open();
}

void SolutionLoader::cancel() {
  if (phase_ == Phase::kNeedsConfirmation) phase_ = Phase::kIdle;
}

bool SolutionLoader::poll() {
  const Phase before = phase_;
  const int d = task_->done.load(std::memory_order_acquire);
  if (phase_ == Phase::kProbing && d == 1) {
    finish_thread();
    {
      std::lock_guard lk(task_->mu);
      probe_ = std::move(task_->probe);
    }
    if (!probe_.status.ok()) {
      error_ = probe_.status;
      phase_ = Phase::kFailed;
    } else if (!probe_.fits_ram) {
      phase_ = Phase::kNeedsConfirmation;
    } else {
      run_open();
    }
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
  return phase_ != before;
}

std::string SolutionLoader::solution_id() const {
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
      return "Not enough free memory: opening needs " + NumberFormat::bytes(probe_.open_bytes);
    case Phase::kOpening:
      return "Opening needs " + NumberFormat::bytes(probe_.open_bytes);
    case Phase::kOpen:
      return {};
    case Phase::kFailed:
      return "Cannot open " + file_.filename().string() + ": " + describe(error_);
  }
  return {};
}

}  // namespace gs::app
