#include "app/solver_registry.hpp"

#include <algorithm>
#include <system_error>

#include "app/workspace.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

namespace {

// Estimate physical RAM via gs::api::estimate on a trivial check or fallback (std-only; C3' forbids OS headers).
uint64_t detect_budget_bytes() {
  // Use a tiny valid gs.spot/2 estimate to query bytes_available without including platform headers in src/app/.
  // 60% of available memory (with a sensible 4 GiB floor so small available snapshots don't aggressively park).
  static constexpr const char* kProbeSpot =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"rake":{"pct":0,"cap":null},"chip_unit":1},)"
      R"("seats":[{"id":"BB","stack":100,"committed":50,"range":"AA"},{"id":"BTN","stack":100,"committed":50,"range":"KK"}],)"
      R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}}})";
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu"})";
  const gs::api::Estimate est = gs::api::estimate(kProbeSpot, opts);
  if (est.status.ok() && est.bytes_available > 0) {
    const uint64_t sixty = uint64_t(0.60 * double(est.bytes_available));
    return std::max<uint64_t>(sixty, 2ull * 1024ull * 1024ull * 1024ull);
  }
  return 8ull * 1024ull * 1024ull * 1024ull;  // safe 8 GiB default fallback
}

}  // namespace

uint64_t SolverRegistry::default_budget_bytes() {
  static const uint64_t kBudget = detect_budget_bytes();
  return kBudget;
}

SolverRegistry::SolverRegistry(std::filesystem::path cache_dir)
    : cache_dir_(std::move(cache_dir)), budget_bytes_(default_budget_bytes()) {}

void SolverRegistry::add(Workspace* w) {
  if (!w) return;
  if (std::find(windows_.begin(), windows_.end(), w) == windows_.end()) windows_.push_back(w);
  note_activated(w);
}

void SolverRegistry::remove(Workspace* w) {
  std::erase(windows_, w);
  last_focus_.erase(w);
}

void SolverRegistry::note_activated(Workspace* w) {
  if (!w) return;
  last_focus_[w] = ++focus_seq_;
}

uint64_t SolverRegistry::total_arena_bytes() const {
  uint64_t sum = 0;
  for (const Workspace* w : windows_) sum += w->arena_bytes();
  return sum;
}

Workspace* SolverRegistry::running_other_than(const Workspace* active) const {
  for (Workspace* w : windows_) {
    if (w == active) continue;
    if (w->job().is_solving()) return w;
  }
  return nullptr;
}

Workspace* SolverRegistry::oldest_parkable(const Workspace* active) const {
  Workspace* best = nullptr;
  uint64_t best_seq = UINT64_MAX;
  for (Workspace* w : windows_) {
    if (w == active || !w->can_park()) continue;
    const auto it = last_focus_.find(w);
    const uint64_t seq = it != last_focus_.end() ? it->second : 0;
    if (!best || seq < best_seq) {
      best = w;
      best_seq = seq;
    }
  }
  return best;
}

std::vector<Workspace*> SolverRegistry::enforce_budget(const Workspace* active, uint64_t reserve_bytes) {
  std::vector<Workspace*> parked;
  if (budget_bytes_ == 0) return parked;
  auto effective_bytes = [&] {
    uint64_t sum = 0;
    for (const Workspace* w : windows_)
      if (!w->parking()) sum += w->arena_bytes();
    return sum;
  };
  while (effective_bytes() + reserve_bytes > budget_bytes_) {
    Workspace* cand = oldest_parkable(active);
    if (!cand) break;
    if (!cand->park(cache_dir_).ok()) break;
    parked.push_back(cand);
  }
  return parked;
}

gs::api::Status SolverRegistry::activate(Workspace* w, std::vector<Workspace*>* parked_others) {
  if (!w) return {};
  note_activated(w);
  std::vector<Workspace*> parked;
  gs::api::Status st;
  if (w->parked() || w->parking()) {
    // Free room BEFORE unparking `w` so the two arenas are not simultaneously resident in RAM.
    parked = enforce_budget(w, w->parked() ? w->parked_bytes() : 0);
    st = w->unpark();
  } else {
    parked = enforce_budget(w);
  }
  if (parked_others) *parked_others = std::move(parked);
  return st;
}

void SolverRegistry::clear_cache() const {
  if (cache_dir_.empty()) return;
  std::error_code ec;
  if (!std::filesystem::exists(cache_dir_, ec)) return;
  for (const auto& entry : std::filesystem::directory_iterator(cache_dir_, ec)) {
    if (ec) break;
    const std::string name = entry.path().filename().string();
    if (name.starts_with("parked-") && entry.path().extension() == ".isol")
      std::filesystem::remove(entry.path(), ec);
  }
}

}  // namespace gs::app
