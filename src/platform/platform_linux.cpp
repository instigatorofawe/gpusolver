// Linux implementation of gpusolver/platform.hpp and the thread services of gpusolver/thread_pool.hpp.
#include <pthread.h>
#include <sched.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs {

namespace {

thread_local std::optional<ThreadQos> tl_qos;

// First line of a sysfs / procfs file, trailing whitespace removed. Empty if unreadable.
std::string read_line(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  if (!f || !std::getline(f, s)) return {};
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

// A non-negative integer file; -1 if unreadable or not a number (e.g. cgroup "max").
long long read_number(const std::string& path) {
  const std::string s = read_line(path);
  if (s.empty() || !std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; })) return -1;
  return std::stoll(s);
}

// The process's cgroup v2 directory (from /proc/self/cgroup "0::<path>"), or "" without cgroup v2.
std::string cgroup_dir() {
  std::ifstream f("/proc/self/cgroup");
  std::string line;
  while (std::getline(f, line))
    if (line.rfind("0::", 0) == 0) return "/sys/fs/cgroup" + line.substr(3);
  return {};
}

// The cgroup v2 memory limit in bytes, walking up to the root; -1 if none.
long long cgroup_memory_limit() {
  std::string dir = cgroup_dir();
  long long best = -1;
  while (!dir.empty() && dir.rfind("/sys/fs/cgroup", 0) == 0) {
    const long long v = read_number(dir + "/memory.max");
    if (v >= 0 && (best < 0 || v < best)) best = v;
    if (dir == "/sys/fs/cgroup") break;
    dir = dir.substr(0, dir.find_last_of('/'));
  }
  return best;
}

std::vector<int> affinity_cpus() {
  std::vector<int> cpus;
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof set, &set) == 0) {
    for (int c = 0; c < CPU_SETSIZE; ++c)
      if (CPU_ISSET(c, &set)) cpus.push_back(c);
  }
  if (cpus.empty()) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    for (int c = 0; c < std::max(1L, n); ++c) cpus.push_back(c);
  }
  return cpus;
}

}  // namespace

CpuTopology cpu_topology() {
  CpuTopology t;
  const std::vector<int> cpus = affinity_cpus();
  t.logical_cpus = int(cpus.size());
  // Per CPU: a speed figure (Arm cpu_capacity, else the max frequency) and its physical core (the sibling
  // list, shared by SMT threads of one core).
  struct Cpu {
    long long speed;
    std::string core;
  };
  std::vector<Cpu> info;
  long long fastest = -1;
  for (int c : cpus) {
    const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(c);
    long long speed = read_number(base + "/cpu_capacity");
    if (speed < 0) speed = read_number(base + "/cpufreq/cpuinfo_max_freq");
    std::string core = read_line(base + "/topology/core_cpus_list");
    if (core.empty()) core = read_line(base + "/topology/thread_siblings_list");
    if (core.empty()) core = std::to_string(c);
    info.push_back({speed, core});
    fastest = std::max(fastest, speed);
  }
  std::set<std::string> perf, eff;
  for (const Cpu& x : info) {
    // Clearly slower cores are efficiency cores; small differences (favoured cores of one type) are not.
    const bool slow = fastest > 0 && x.speed >= 0 && double(x.speed) < 0.8 * double(fastest);
    (slow ? eff : perf).insert(x.core);
  }
  t.performance_cores = int(perf.size());
  t.efficiency_cores = int(eff.size());
  if (t.performance_cores == 0) t.performance_cores = std::max(1, t.logical_cpus - t.efficiency_cores);
  if (t.logical_cpus == 0) t.logical_cpus = 1, t.performance_cores = 1, t.efficiency_cores = 0;
  return t;
}

bool set_current_thread_qos(ThreadQos qos) {
  const bool batch = qos == ThreadQos::kUtility || qos == ThreadQos::kBackground;
  sched_param p{};
  p.sched_priority = 0;
  if (pthread_setschedparam(pthread_self(), batch ? SCHED_BATCH : SCHED_OTHER, &p) != 0) return false;
  tl_qos = qos;
  return true;
}

std::optional<ThreadQos> current_thread_qos() { return tl_qos; }

void set_current_thread_name(const char* name) {
  char buf[16] = {};  // the kernel keeps 15 characters + NUL
  std::snprintf(buf, sizeof buf, "%s", name);
  pthread_setname_np(pthread_self(), buf);
}

bool set_current_thread_time_constraint(std::int64_t, std::int64_t, std::int64_t) { return false; }

namespace platform {

std::uint64_t physical_memory_bytes() {
  const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
  std::uint64_t mem = pages > 0 && page > 0 ? std::uint64_t(pages) * std::uint64_t(page) : 0;
  const long long limit = cgroup_memory_limit();
  if (limit > 0 && (mem == 0 || std::uint64_t(limit) < mem)) mem = std::uint64_t(limit);
  return mem;
}

std::uint64_t available_memory_bytes() {
  std::uint64_t avail = 0;
  {
    std::ifstream f("/proc/meminfo");
    std::string key;
    unsigned long long kb = 0;
    std::string unit;
    while (f >> key >> kb) {
      std::getline(f, unit);
      if (key == "MemAvailable:") {
        avail = std::uint64_t(kb) * 1024;
        break;
      }
    }
  }
  const long long limit = cgroup_memory_limit();
  if (limit > 0) {
    long long used = read_number(cgroup_dir() + "/memory.current");
    if (used < 0) used = 0;
    const std::uint64_t headroom = limit > used ? std::uint64_t(limit - used) : 0;
    if (avail == 0 || headroom < avail) avail = headroom;
  }
  if (avail == 0) avail = physical_memory_bytes() / 2;
  return avail;
}

std::string machine_model() {
  std::ifstream f("/proc/cpuinfo");
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("model name", 0) == 0) {
      const std::size_t colon = line.find(':');
      if (colon == std::string::npos) break;
      std::string v = line.substr(colon + 1);
      v.erase(0, v.find_first_not_of(" \t"));
      if (!v.empty()) return v;
    }
  }
  std::string dt = read_line("/sys/firmware/devicetree/base/model");  // Arm boards
  while (!dt.empty() && dt.back() == '\0') dt.pop_back();
  if (!dt.empty()) return dt;
  utsname u{};
  if (uname(&u) == 0) return u.machine;
  return {};
}

}  // namespace platform
}  // namespace gs
