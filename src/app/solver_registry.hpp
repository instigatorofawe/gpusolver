// C3' app core: SolverRegistry, managing live arenas across open windows (gui.md §3.7; package U5).
//
// Responsibilities:
// 1. One-solving-job rule: at most one Workspace runs a solve at a time (running_other_than() lets the shell
//    offer to stop the first before starting Go in a second window).
// 2. Memory budget & parking: finished / opened arenas may stay alive within a budget (default 60% of physical
//    RAM, overridable for tests); beyond it, the oldest unfocused idle window is parked (browse-mode windows
//    unload their Solution; live jobs save Standard to a cache file and release their arena) and automatically
//    reloaded when the user focuses it again.
// UI thread only.
#pragma once

#include <cstdint>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

class Workspace;

class SolverRegistry {
 public:
  explicit SolverRegistry(std::filesystem::path cache_dir = {});

  void set_cache_dir(std::filesystem::path dir) { cache_dir_ = std::move(dir); }
  const std::filesystem::path& cache_dir() const { return cache_dir_; }

  // Memory budget in bytes (default 60% of physical RAM; 0 disables automatic parking).
  void set_budget_bytes(uint64_t bytes) { budget_bytes_ = bytes; }
  uint64_t budget_bytes() const { return budget_bytes_; }
  static uint64_t default_budget_bytes();

  void add(Workspace* w);
  void remove(Workspace* w);
  void note_activated(Workspace* w);

  // Total live arena bytes across all registered windows.
  uint64_t total_arena_bytes() const;
  bool over_budget() const { return budget_bytes_ > 0 && total_arena_bytes() > budget_bytes_; }

  // One-solving-job rule: another window that is currently Running or Stopping, or nullptr.
  Workspace* running_other_than(const Workspace* active) const;

  // Oldest unfocused parkable window, or nullptr if none can be parked.
  Workspace* oldest_parkable(const Workspace* active) const;

  // Parks oldest unfocused idle windows until total_arena_bytes() + reserve_bytes <= budget_bytes_
  // (or none can park). Returns the windows that were parked.
  std::vector<Workspace*> enforce_budget(const Workspace* active, uint64_t reserve_bytes = 0);

  // Focus activation: records focus order, unparks `w` if parked, then enforces the budget on other windows.
  gs::api::Status activate(Workspace* w, std::vector<Workspace*>* parked_others = nullptr);

  // Removes any leftover cache files in cache_dir_ (called on clean shutdown).
  void clear_cache() const;

 private:
  std::filesystem::path cache_dir_;
  uint64_t budget_bytes_ = 0;
  uint64_t focus_seq_ = 0;
  std::vector<Workspace*> windows_;
  std::unordered_map<const Workspace*, uint64_t> last_focus_;
};

}  // namespace gs::app
