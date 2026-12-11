#include "app/spot_estimate.hpp"

#include <atomic>
#include <cmath>
#include <mutex>
#include <nlohmann/json.hpp>

#include "app/format.hpp"

namespace gs::app {

std::string estimate_engine_id(const std::string& engine_id) {
  // The heads-up engine's test ids ("hu_postflop_stub*", "hu_postflop_fixtures") estimate as hu_postflop; a
  // real engine whose id extends it (PL4b: hu_postflop_omaha) is its own.
  const bool hu_test_id = engine_id.starts_with("hu_postflop_stub") || engine_id == "hu_postflop_fixtures";
  return hu_test_id ? std::string("hu_postflop") : engine_id;
}

std::string estimate_cache_key(const std::string& spot_json, const gs::api::EngineOptions& options) {
  return spot_json + "\n" + estimate_engine_id(options.engine_id) + "\n" + options.engine_json;
}

uint64_t estimate_host_bytes(const gs::api::Estimate& e) {
  uint64_t total = e.bytes;
  const auto d = nlohmann::json::parse(e.details_json.empty() ? "{}" : e.details_json, nullptr, false);
  if (!d.is_object()) return total;
  auto u64 = [](const nlohmann::json& obj, const char* key) -> uint64_t {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_number_unsigned() ? it->get<uint64_t>() : 0;
  };
  if (const auto it = d.find("gpu"); it != d.end() && it->is_object()) {
    const uint64_t gpu_host = u64(*it, "host_bytes");
    if (gpu_host > 0)
      total = std::max(total, gpu_host);
    else
      total += u64(*it, "host_pinned_bytes");
  }
  total += u64(d, "tree_bytes");
  total += u64(d, "value_bytes");
  total = std::max(total, u64(d, "host_bytes"));
  return total;
}

MemoryCheck check_memory(uint64_t bytes, uint64_t available, double warn_fraction) {
  if (available == 0) return MemoryCheck::kOk;
  const double share = double(bytes) / double(available);
  if (share > kMemoryRefuseFraction) return MemoryCheck::kExceeds;
  if (share > warn_fraction) return MemoryCheck::kWarn;
  return MemoryCheck::kOk;
}

EstimateView present_estimate(const gs::api::Estimate& e, double memory_warning, const gs::api::Targets* targets) {
  EstimateView v;
  v.warnings = e.warnings;
  if (!e.status.ok()) {
    v.state = EstimateView::State::kError;
    v.headline = e.status.message.empty() ? "no estimate" : e.status.message;
    if (e.bytes_available > 0)
      v.rows.push_back({"available", NumberFormat::bytes(e.bytes_available), false});
    return v;
  }
  // Decisions and boards per street, in street order: "18 / 162 / 1,412".
  static constexpr const char* kLetter[] = {"P", "F", "T", "R"};
  std::string streets, decisions, boards;
  for (const auto& s : e.streets) {
    const char* l = kLetter[std::min<size_t>(size_t(s.street), 3)];
    streets += std::string(streets.empty() ? "" : "/") + l;
    decisions += (decisions.empty() ? "" : " / ") + NumberFormat::thousands(s.decisions);
    boards += (boards.empty() ? "" : " / ") + NumberFormat::thousands(s.boards);
  }
  if (!streets.empty()) {
    v.rows.push_back({"decisions " + streets, decisions, false});
    v.rows.push_back({"boards", boards, false});
  }
  const uint64_t host_bytes = estimate_host_bytes(e);
  const MemoryCheck mem = check_memory(host_bytes, e.bytes_available, memory_warning);
  const bool ram_red = mem != MemoryCheck::kOk;
  std::string mem_text = NumberFormat::bytes(e.bytes) + " (fp32)";
  if (host_bytes > e.bytes) mem_text += " + host " + NumberFormat::bytes(host_bytes - e.bytes) + " = " + NumberFormat::bytes(host_bytes);
  v.rows.push_back({"memory", std::move(mem_text), ram_red});
  if (e.bytes_available > 0) {
    const char* tag = mem == MemoryCheck::kExceeds
                          ? (host_bytes > e.bytes_available ? "  exceeds RAM" : "  exceeds 95% limit")
                          : mem == MemoryCheck::kWarn ? "  too much"
                                                      : "  OK";
    v.rows.push_back({"available", NumberFormat::bytes(e.bytes_available) + tag, ram_red});
  }
  // The backend and the GPU check (eng_followups.md §1): details_json {"backend", "gpu_device", "gpu_resident",
  // "gpu_max_buffer", "fits_gpu", "gpu_used", "gpu": {"fraction", "device_bytes", "memory_available", ...}}.
  // Metal shares the RAM and has a per-buffer limit; a resident device (CUDA) holds a share of the river boards
  // in its own memory, as much as fits.
  bool gpu_red = false;
  const auto d = nlohmann::json::parse(e.details_json.empty() ? "{}" : e.details_json, nullptr, false);
  if (d.is_object() && d.value("backend", std::string()) == "hybrid") {
    const std::string device = d.contains("gpu_device") && d["gpu_device"].is_string() ? d["gpu_device"].get<std::string>() : "";
    const bool resident = d.value("gpu_resident", false);
    const uint64_t max = d.value("gpu_max_buffer", uint64_t(0));
    const bool fits = d.value("fits_gpu", false);
    const bool used = d.value("gpu_used", true);
    const auto* g = d.contains("gpu") && d["gpu"].is_object() ? &d["gpu"] : nullptr;
    std::string text;
    if (device.empty() && max == 0) {
      text = "no GPU (runs on the CPU)";
    } else if (!fits) {
      text = "exceeds " + NumberFormat::bytes(max);
      gpu_red = true;
    } else if (!used) {
      text = "runs on the CPU (see the notes)";
    } else if (resident && g) {
      const double fraction = g->value("fraction", 0.0);
      text = NumberFormat::percent(fraction, 0) + " of the river boards";
      if (g->value("device_bytes", uint64_t(0)) > 0)
        text += ", " + NumberFormat::bytes(g->value("device_bytes", uint64_t(0))) + " of " +
                NumberFormat::bytes(g->value("memory_available", uint64_t(0))) + " free";
    } else {
      text = "OK";
    }
    v.rows.push_back({resident ? "GPU memory" : "GPU buffer", text, gpu_red});
    const bool on_gpu = used && fits && (!device.empty() || max > 0);
    v.rows.push_back({"backend", !on_gpu ? "cpu" : device.empty() ? "hybrid" : "hybrid (CPU + " + device + ")", false});
  } else if (d.is_object() && d.contains("backend") && d["backend"].is_string()) {
    v.rows.push_back({"backend", d["backend"].get<std::string>(), false});
  }
  // A rough time to target only once the engine has a per-iteration model (gui.md §2.3).
  if (e.est_ms_per_iteration > 0) {
    std::string t = NumberFormat::fixed(e.est_ms_per_iteration, 1) + " ms / iteration";
    if (targets && targets->max_iterations > 0)
      t += ", max " + NumberFormat::seconds(e.est_ms_per_iteration * targets->max_iterations / 1000.0);
    v.rows.push_back({"est. time", t + " (rough)", false});
  }
  v.state = ram_red || gpu_red ? EstimateView::State::kWarning : EstimateView::State::kOk;
  v.headline = NumberFormat::bytes(host_bytes) +
               (mem == MemoryCheck::kExceeds
                    ? (host_bytes > e.bytes_available ? ", exceeds available memory" : ", exceeds 95% of available memory")
                : mem == MemoryCheck::kWarn ? ", too large for the available memory"
                : gpu_red                   ? ", exceeds the GPU buffer (hybrid)"
                                            : ", fits");
  return v;
}

// ---------------------------------------------------------------------------------------------------------

struct EstimateWorker::Shared {
  std::atomic<uint64_t> latest{0};  // the newest submitted request; older answers are dropped
  std::atomic<bool> alive{true};
  std::atomic<uint64_t> running{0};  // submitted - finished
};

EstimateWorker::EstimateWorker(UiPoster post)
    : shared_(std::make_shared<Shared>()), post_(std::move(post)), worker_(std::make_unique<QueryWorker>()) {}

EstimateWorker::~EstimateWorker() {
  shared_->alive = false;
  worker_.reset();  // finishes a running estimate (tens of ms at most) and joins
}

void EstimateWorker::request(std::string spot_json, gs::api::EngineOptions options, Clock::time_point now) {
  spot_ = std::move(spot_json);
  options_ = std::move(options);
  options_.engine_id = estimate_engine_id(options_.engine_id);
  requested_at_ = now;
  has_request_ = true;
}

bool EstimateWorker::running() const { return shared_->running.load() > 0; }

bool EstimateWorker::tick(Clock::time_point now) {
  if (!has_request_ || now - requested_at_ < kDebounce) return false;
  has_request_ = false;
  const uint64_t seq = ++submitted_;
  shared_->latest = seq;
  ++shared_->running;
  std::weak_ptr<Shared> weak = shared_;
  worker_->submit([weak, seq, spot = spot_, options = options_, post = post_, this]() {
    auto sh = weak.lock();
    if (!sh) return;
    if (sh->latest.load() != seq || !sh->alive) {  // superseded before it started
      --sh->running;
      return;
    }
    gs::api::Estimate e = gs::api::estimate(spot, options);
    --sh->running;
    if (!post) return;
    post([weak, seq, spot = std::move(spot), options = std::move(options), e = std::move(e), this]() {
      auto s = weak.lock();
      if (!s || !s->alive || s->latest.load() != seq) return;  // the worker is gone, or a newer one runs
      ++answered_;
      if (on_result) on_result(spot, options, e);
    });
  });
  return true;
}

}  // namespace gs::app
