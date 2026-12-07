// Hybrid backend: process-wide accounting of the memory of devices with their own memory (resident shards:
// CudaDevice, and the test-only ResidentHostDevice that models it). docs/design/eng_followups.md §3.
//
// Several HybridSolvers can be built at once in one process (GUI documents, batch solves). Each sizes its
// share of the river boards from the device memory that is free when it is set up (HybridSolverOptions::
// gpu_memory_budget = 0: the free memory less a reserve). Without coordination two setups could both read the
// same free figure before either allocates, both plan for it, and the second's allocations would fail (or,
// worse, succeed and starve the CUDA context). So:
//
// * Setup gate. A resident device takes setup() in its constructor, before it reads the free memory, and
//   releases it once its allocations are done (end of upload_tables) or when it is destroyed (setup failed).
//   Setups therefore run one at a time, and each one's free-memory reading already reflects the memory of
//   every solver set up before it: the free memory is split in setup order (the first takes what its
//   fraction needs, the next what is left; one that cannot hold a river board falls back to cpu).
//   A constructor waits while another solver is being set up (at most its allocation and its first upload of
//   the shards, about a second for a 10 GiB shard set).
// * Bytes in use. Devices report what they hold (allocated / freed); in_use() is the process's total, for
//   logs and tests, and for ResidentHostDevice's capacity model.
// * Test hook: fail_after = n >= 0 makes the (n+1)-th next device allocation fail (std::runtime_error, as a
//   real out-of-memory does), so the clean-up and the cpu fallback can be tested on every device that checks
//   it (CudaDevice: every cudaMalloc; ResidentHostDevice: its upload; not Metal, whose memory is the arena).
//
// Header-only: the function-local static is one object per process (inline function).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>

namespace gs::hybrid {

// A device allocation that does not fit (a budget, or the device's memory), where the caller can carry on
// unchanged (node locking's device copies, gpu_device.hpp). A std::bad_alloc, so callers that know nothing of
// devices report it as out of memory; what() says which device and how much.
class DeviceOutOfMemory : public std::bad_alloc {
 public:
  explicit DeviceOutOfMemory(const std::string& m) : msg_(m) {}
  const char* what() const noexcept override { return msg_.what(); }

 private:
  std::runtime_error msg_;  // a reference-counted message: copies do not throw
};

class DeviceMemoryLedger {
 public:
  static DeviceMemoryLedger& process() {
    static DeviceMemoryLedger ledger;
    return ledger;
  }

  // The setup gate (see above). Held by one device setup at a time; recursive use deadlocks.
  std::unique_lock<std::mutex> setup() { return std::unique_lock<std::mutex>(setup_mu_); }

  void allocated(size_t bytes) { in_use_.fetch_add(bytes, std::memory_order_relaxed); }
  void freed(size_t bytes) { in_use_.fetch_sub(bytes, std::memory_order_relaxed); }
  // Device bytes held by the process's resident devices (as they reported them).
  size_t in_use() const { return in_use_.load(std::memory_order_relaxed); }

  // Test hook (see above): fail_after >= 0 lets that many more device allocations succeed and makes the next
  // one fail (then it is -1 again: no failure). Each device allocation calls take_allocation_failure() first.
  std::atomic<int> fail_after{-1};
  bool take_allocation_failure() {
    int v = fail_after.load();
    while (v >= 0 && !fail_after.compare_exchange_weak(v, v - 1)) {
    }
    return v == 0;
  }

 private:
  DeviceMemoryLedger() = default;
  std::mutex setup_mu_;
  std::atomic<size_t> in_use_{0};
};

}  // namespace gs::hybrid
