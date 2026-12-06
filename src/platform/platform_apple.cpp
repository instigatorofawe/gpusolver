// macOS implementation of gpusolver/platform.hpp and the thread services of gpusolver/thread_pool.hpp.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <sys/qos.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <string>
#include <utility>

#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs {

namespace {

qos_class_t to_qos(ThreadQos q) {
  switch (q) {
    case ThreadQos::kUserInteractive:
      return QOS_CLASS_USER_INTERACTIVE;
    case ThreadQos::kUserInitiated:
      return QOS_CLASS_USER_INITIATED;
    case ThreadQos::kDefault:
      return QOS_CLASS_DEFAULT;
    case ThreadQos::kUtility:
      return QOS_CLASS_UTILITY;
    case ThreadQos::kBackground:
      return QOS_CLASS_BACKGROUND;
  }
  return QOS_CLASS_DEFAULT;
}

int sysctl_int(const char* name) {
  int v = 0;
  std::size_t len = sizeof v;
  if (sysctlbyname(name, &v, &len, nullptr, 0) != 0) return 0;
  return v;
}

}  // namespace

CpuTopology cpu_topology() {
  CpuTopology t;
  t.logical_cpus = sysctl_int("hw.ncpu");
  t.performance_cores = sysctl_int("hw.perflevel0.physicalcpu");
  t.efficiency_cores = sysctl_int("hw.perflevel1.physicalcpu");
  if (t.performance_cores == 0) t.performance_cores = t.logical_cpus;
  if (t.logical_cpus == 0) t.logical_cpus = 1, t.performance_cores = 1;
  return t;
}

bool set_current_thread_qos(ThreadQos qos) { return pthread_set_qos_class_self_np(to_qos(qos), 0) == 0; }

// QoS classes can be raised again on Apple platforms: a plain thread will do.
std::thread start_thread_at_base_priority(std::function<void()> fn) { return std::thread(std::move(fn)); }

bool current_thread_below_base_priority() { return false; }

std::optional<ThreadQos> current_thread_qos() {
  switch (qos_class_self()) {
    case QOS_CLASS_USER_INTERACTIVE:
      return ThreadQos::kUserInteractive;
    case QOS_CLASS_USER_INITIATED:
      return ThreadQos::kUserInitiated;
    case QOS_CLASS_DEFAULT:
      return ThreadQos::kDefault;
    case QOS_CLASS_UTILITY:
      return ThreadQos::kUtility;
    case QOS_CLASS_BACKGROUND:
      return ThreadQos::kBackground;
    default:
      return std::nullopt;
  }
}

void set_current_thread_name(const char* name) { pthread_setname_np(name); }

bool set_current_thread_time_constraint(std::int64_t period_ns, std::int64_t computation_ns,
                                        std::int64_t constraint_ns) {
  mach_timebase_info_data_t tb;
  if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0) return false;
  // Darwin rejects computation < 50 us (KERN_INVALID_ARGUMENT, measured on macOS 26); clamp instead.
  constexpr std::int64_t kMinComputationNs = 50'000;
  if (computation_ns < kMinComputationNs) computation_ns = kMinComputationNs;
  if (constraint_ns < computation_ns) constraint_ns = computation_ns;
  auto ticks = [&](std::int64_t ns) { return std::uint32_t(double(ns) * tb.denom / tb.numer); };
  thread_time_constraint_policy_data_t pol;
  pol.period = ticks(period_ns);
  pol.computation = ticks(computation_ns);
  pol.constraint = ticks(constraint_ns);
  pol.preemptible = 1;
  const mach_port_t self = pthread_mach_thread_np(pthread_self());
  return thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&pol),
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}

namespace platform {

std::uint64_t physical_memory_bytes() {
  std::uint64_t mem = 0;
  std::size_t len = sizeof mem;
  if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) != 0) return 0;
  return mem;
}

std::uint64_t available_memory_bytes() {
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
  vm_size_t page = 0;
  if (host_page_size(mach_host_self(), &page) == KERN_SUCCESS &&
      host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &n) ==
          KERN_SUCCESS)
    return (std::uint64_t(vm.free_count) + vm.inactive_count + vm.purgeable_count + vm.speculative_count) * page;
  return physical_memory_bytes() / 2;
}

std::uint64_t peak_rss_bytes() {
  rusage ru{};
  if (getrusage(RUSAGE_SELF, &ru) != 0 || ru.ru_maxrss < 0) return 0;
  return std::uint64_t(ru.ru_maxrss);  // bytes on macOS
}

std::uint64_t last_level_cache_bytes() {
  // Per performance level: its L2 (the last level the CPU reports; the SLC is not) times its clusters.
  const int levels = std::max(1, sysctl_int("hw.nperflevels"));
  std::uint64_t total = 0;
  for (int l = 0; l < levels; ++l) {
    const std::string p = "hw.perflevel" + std::to_string(l) + ".";
    std::uint64_t l2 = 0;
    std::size_t len = sizeof l2;
    if (sysctlbyname((p + "l2cachesize").c_str(), &l2, &len, nullptr, 0) != 0) l2 = 0;
    const int cpus = sysctl_int((p + "logicalcpu").c_str()), per = sysctl_int((p + "cpusperl2").c_str());
    if (l2 > 0 && cpus > 0) total += l2 * std::uint64_t(per > 0 ? (cpus + per - 1) / per : 1);
  }
  if (total == 0) {  // no per-level figures: the machine-wide L3, else L2
    for (const char* name : {"hw.l3cachesize", "hw.l2cachesize"}) {
      std::uint64_t v = 0;
      std::size_t len = sizeof v;
      if (sysctlbyname(name, &v, &len, nullptr, 0) == 0 && v > 0) return v;
    }
  }
  return total;
}

std::string machine_model() {
  char model[128] = {};
  std::size_t len = sizeof model - 1;
  if (sysctlbyname("hw.model", model, &len, nullptr, 0) != 0) return {};
  return model;
}

}  // namespace platform
}  // namespace gs
