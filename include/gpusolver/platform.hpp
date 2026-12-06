// Operating-system services that differ between macOS and Linux (docs/design/multiplatform.md §3).
//
// Core code calls these instead of Mach / sysctl / procfs directly; src/platform/platform_apple.cpp and
// src/platform/platform_linux.cpp implement them. Thread QoS, topology and naming are declared in
// thread_pool.hpp (they predate this header) and are implemented in the same files.
#pragma once

#include <cstdint>
#include <ctime>
#include <string>

namespace gs::platform {

// Total RAM in bytes, capped by the process's cgroup memory limit on Linux. 0 if unknown.
std::uint64_t physical_memory_bytes();

// Memory the process could take without paging, roughly. macOS: free + inactive + purgeable + speculative
// pages. Linux: MemAvailable, capped by the cgroup limit's headroom. 0 if unknown.
std::uint64_t available_memory_bytes();

// A short machine description for solution files: "Mac16,8" on macOS, the CPU model name on Linux
// ("AMD Ryzen 7 9700X 8-Core Processor"), else the architecture. Empty if unknown.
std::string machine_model();

// Monotonic clock in nanoseconds (does not advance while the machine sleeps on macOS).
inline std::int64_t monotonic_ns() {
#if defined(__APPLE__)
  return std::int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
#else
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return std::int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
#endif
}

// One step of a spin-wait loop: yields pipeline resources to the sibling hardware thread and keeps the
// polled cache line quiet.
inline void cpu_pause() {
#if defined(__aarch64__)
  __builtin_arm_isb(15);  // ~ tens of ns on Apple cores; lighter on the shared line than a tight load loop
#elif defined(__x86_64__)
  __builtin_ia32_pause();
#endif
}

}  // namespace gs::platform
