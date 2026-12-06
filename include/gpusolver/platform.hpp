// Operating-system services that differ between macOS and Linux (docs/design/multiplatform.md §3).
//
// Core code calls these instead of Mach / sysctl / procfs directly; src/platform/platform_apple.cpp and
// src/platform/platform_linux.cpp implement them. Thread QoS, topology and naming are declared in
// thread_pool.hpp (they predate this header) and are implemented in the same files.
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>

namespace gs::platform {

// Compile-time facts about the target (docs/design/multiplatform.md §11.1). One binary targets one
// platform, so these are constants rather than template parameters; tests that reason about another
// platform name the values they need explicitly.
struct PlatformTraits {
#if defined(__APPLE__) && defined(__aarch64__)
  static constexpr std::size_t kCacheLine = 128;   // Apple M-series L1/L2 line
  static constexpr std::size_t kMinOsPage = 16384; // Apple Silicon VM page
#else
  static constexpr std::size_t kCacheLine = 64;    // x86-64 and the usual Linux / Windows arm64 cores
  static constexpr std::size_t kMinOsPage = 4096;  // smallest page the target can run with (Linux arm64
                                                   // kernels may use 16 / 64 KiB; mmap is aligned to those)
#endif
  // Widest vector register of the compile target (P2b sizes the CPU kernels' lanes from it).
#if defined(__AVX512F__)
  static constexpr std::size_t kSimdBytes = 64;
#elif defined(__AVX2__) || defined(__AVX__)
  static constexpr std::size_t kSimdBytes = 32;
#else
  static constexpr std::size_t kSimdBytes = 16;    // NEON, SSE2
#endif
  // Alignment for vector scratch buffers: enough for any target's widest load (AVX-512).
  static constexpr std::size_t kVectorAlign = 64;
};

// Total RAM in bytes, capped by the process's cgroup memory limit on Linux. 0 if unknown.
std::uint64_t physical_memory_bytes();

// Memory the process could take without paging, roughly. macOS: free + inactive + purgeable + speculative
// pages. Linux: MemAvailable, capped by the cgroup limit's headroom. 0 if unknown.
std::uint64_t available_memory_bytes();

// Peak resident set size of this process in bytes (getrusage: ru_maxrss is bytes on macOS, KiB on Linux).
// 0 if unknown.
std::uint64_t peak_rss_bytes();

// Total capacity of the CPU's last-level caches in bytes: the sum over the distinct cache instances of the
// highest level (macOS: each performance level's L2 per cluster, e.g. 2 x 16 MiB + 4 MiB on an M4 Pro; Linux:
// sysfs, e.g. one 32 MiB L3 on a Ryzen 7 9700X). 0 if unknown. The hybrid backend's automatic choice
// compares the arena with it (spot::auto_backend).
std::uint64_t last_level_cache_bytes();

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
