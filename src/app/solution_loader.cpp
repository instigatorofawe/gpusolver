#include "app/solution_loader.hpp"

#include <nlohmann/json.hpp>

#include "app/errors.hpp"
#include "gpusolver/api/threads.hpp"

namespace gs::app {

using gs::api::Code;
using nlohmann::json;

SolutionLoader::~SolutionLoader() {
  join();
  if (open_result_) gs_api_solution_release(open_result_);
}

void SolutionLoader::join() {
  if (thread_.joinable()) thread_.join();
}

gs::api::Status SolutionLoader::start(const std::filesystem::path& file) {
  if (busy()) return {Code::kBusy, "a solution is already opening", ""};
  join();
  file_ = file;
  probe_ = {};
  solution_.reset();
  error_ = {};
  done_.store(0);
  phase_ = Phase::kProbing;
  thread_ = std::thread([this, path = file.string()] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::SolutionProbe p = gs::api::probe_solution(path);
    {
      std::lock_guard lk(mu_);
      probe_result_ = std::move(p);
    }
    done_.store(1, std::memory_order_release);
  });
  return {};
}

void SolutionLoader::run_open() {
  join();
  done_.store(0);
  phase_ = Phase::kOpening;
  thread_ = std::thread([this, path = file_.string()] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::Status st;
    gs::api::Solution* s = gs::api::solution_open(path, 0, st);
    {
      std::lock_guard lk(mu_);
      open_result_ = s;
      open_status_ = std::move(st);
    }
    done_.store(2, std::memory_order_release);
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
  const int d = done_.load(std::memory_order_acquire);
  if (phase_ == Phase::kProbing && d == 1) {
    join();
    {
      std::lock_guard lk(mu_);
      probe_ = std::move(probe_result_);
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
    join();
    gs::api::Solution* s = nullptr;
    {
      std::lock_guard lk(mu_);
      s = open_result_;
      open_result_ = nullptr;
      error_ = open_status_;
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
