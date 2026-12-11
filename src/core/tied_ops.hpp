// Internal: the host side of bucket-tied training (gpusolver/solver_tied.hpp; MC11b) on a CpuEngine's arena,
// shared by CpuSolver and HybridSolver<Device>. Not installed.
//
// Every operation runs on the engine's pool with a decomposition that does not depend on the thread count, so
// the results do not either. `skip_device`: leave out the river instances on the boards the engine offloads
// (OffloadPlan::gpu_end; a resident device expands and contracts those itself).
#pragma once

#include <cstdint>
#include <vector>

#include "cpu_engine.hpp"
#include "gpusolver/solver_tied.hpp"

namespace gs::detail {

struct TiedScratch {
  std::vector<double> partial;  // contract: per board chunk of one node, buckets x actions
  // Work items (node, first board, end board) per player, built once.
  struct Item {
    uint32_t node;
    int32_t b0, b1;
  };
  std::array<std::vector<Item>, 2> items;
};

// Throws std::logic_error unless the engine can train bucket-tied.
void tied_check(const CpuEngine& e, const char* who);
// One training traversal of p with every DCFR factor 0 (CpuEngine::train_traversal).
void tied_traverse(CpuEngine& e, int p);

void tied_expand(CpuEngine& e, TiedScratch& s, int q, const TiedTables& t, const double* R, const TiedBuckets& ids,
                 bool skip_device);
void tied_contract(CpuEngine& e, TiedScratch& s, int p, const TiedTables& t, const TiedBuckets& ids, double weight,
                   double* acc, bool skip_device);
void tied_write_average(CpuEngine& e, TiedScratch& s, const TiedTables& t, const double* C, const TiedBuckets& ids,
                        bool skip_device);

// MC11c coupling: the root reach of q (the engine's initial weights, the reach every traversal starts from) and p's
// root cfvs of the last traversal (host rows: the root is never a device board).
void tied_set_root_reach(CpuEngine& e, int q, std::span<const float> w);
std::span<const float> tied_root_cfv(const CpuEngine& e, int p);

// CpuSolver's TiedAccess: everything on the host arena.
class CpuTiedAccess final : public TiedAccess {
 public:
  explicit CpuTiedAccess(CpuEngine& e) : e_(e) {}
  void check() const override { tied_check(e_, "CpuSolver"); }
  void expand(int q, const TiedTables& t, const double* R, const TiedBuckets& ids) override {
    tied_expand(e_, s_, q, t, R, ids, false);
  }
  void traverse(int p) override { tied_traverse(e_, p); }
  void contract(int p, const TiedTables& t, const TiedBuckets& ids, double weight, double* acc) override {
    tied_contract(e_, s_, p, t, ids, weight, acc, false);
  }
  void write_average(const TiedTables& t, const double* C, const TiedBuckets& ids) override {
    tied_write_average(e_, s_, t, C, ids, false);
  }
  void set_root_reach(int q, std::span<const float> w) override { tied_set_root_reach(e_, q, w); }
  std::span<const float> root_cfv(int p) const override { return tied_root_cfv(e_, p); }

 private:
  CpuEngine& e_;
  TiedScratch s_;
};

// True if river instance board rb of the engine lies on the offloaded boards.
inline bool tied_on_device(const CpuEngine& e, int rb) {
  if (!e.offload || e.river_root) return false;
  const int t = e.layout.parent_board(Street::kRiver, rb);
  return rb < e.oplan.gpu_end[size_t(t)];
}

}  // namespace gs::detail
