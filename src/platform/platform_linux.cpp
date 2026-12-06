// Linux implementation of gpusolver/platform.hpp and the thread services of gpusolver/thread_pool.hpp.
#include <pthread.h>
#include <sched.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs {

namespace {

// The class last applied successfully on this thread. Not inherited by new threads (the kernel policy is),
// so a pool worker reports nullopt until the pool sets its class.
thread_local std::optional<ThreadQos> tl_qos;

// First line of a sysfs / procfs file, trailing whitespace removed. Empty if unreadable.
std::string read_line(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  if (!f || !std::getline(f, s)) return {};
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

// A non-negative integer; -1 if empty, not a number (e.g. cgroup "max") or out of range.
long long parse_number(std::string_view s) {
  long long v = -1;
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  return ec == std::errc() && end == s.data() + s.size() && v >= 0 ? v : -1;
}
long long read_number(const std::string& path) { return parse_number(read_line(path)); }

// A key's value in a "key value" file such as memory.stat; -1 if absent.
long long read_keyed(const std::string& path, const std::string& key) {
  std::ifstream f(path);
  std::string k;
  long long v = 0;
  while (f >> k >> v)
    if (k == key) return v;
  return -1;
}

bool exists(const std::string& path) { return access(path.c_str(), F_OK) == 0; }

// A kernel CPU list ("0-3,8,10-11") as a set of CPU numbers.
std::set<int> parse_cpu_list(const std::string& s) {
  std::set<int> out;
  std::size_t i = 0;
  while (i < s.size()) {
    const std::size_t comma = s.find(',', i);
    const std::string part = s.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
    const std::size_t dash = part.find('-');
    const long long lo = parse_number(part.substr(0, dash));
    const long long hi = dash == std::string::npos ? lo : parse_number(part.substr(dash + 1));
    if (lo >= 0 && hi >= lo && hi < (1 << 20))
      for (long long c = lo; c <= hi; ++c) out.insert(int(c));
    if (comma == std::string::npos) break;
    i = comma + 1;
  }
  return out;
}

// cgroup hierarchy of this process: the v2 unified one (also when mounted at /sys/fs/cgroup/unified on
// hybrid hosts) or the v1 hierarchy of one controller. `base` is the mount, `path` the process's cgroup.
struct Cgroup {
  std::string base, path;
  bool v2 = false;
  explicit operator bool() const { return !base.empty(); }
};

Cgroup find_cgroup(const std::string& v1_controller) {
  std::ifstream f("/proc/self/cgroup");
  std::string line;
  Cgroup v1, v2;
  while (std::getline(f, line)) {
    // "<id>:<controllers>:<path>"
    const std::size_t c1 = line.find(':'), c2 = line.find(':', c1 + 1);
    if (c1 == std::string::npos || c2 == std::string::npos) continue;
    const std::string controllers = line.substr(c1 + 1, c2 - c1 - 1), path = line.substr(c2 + 1);
    if (controllers.empty()) {
      for (const char* root : {"/sys/fs/cgroup", "/sys/fs/cgroup/unified"})
        if (exists(std::string(root) + "/cgroup.controllers")) {
          v2 = {root, path, true};
          break;
        }
    } else {
      std::size_t i = 0;
      while (i <= controllers.size()) {
        const std::size_t comma = controllers.find(',', i);
        const std::string name = controllers.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        if (name == v1_controller) {
          // The mount is named after the controller list ("cpu,cpuacct") or the controller alone.
          for (const std::string& m : {controllers, v1_controller})
            if (exists("/sys/fs/cgroup/" + m)) {
              v1 = {"/sys/fs/cgroup/" + m, path, false};
              break;
            }
        }
        if (comma == std::string::npos) break;
        i = comma + 1;
      }
    }
  }
  // Prefer v2 only if it actually has the controller enabled at its root.
  if (v2) {
    const std::string ctl = " " + read_line(v2.base + "/cgroup.controllers") + " ";  // space-separated names
    if (ctl.find(" " + v1_controller + " ") != std::string::npos || !v1) return v2;
  }
  return v1;
}

// Calls fn(dir) for the process's cgroup directory and each ancestor up to the mount. Inside a cgroup
// namespace the path is "/" and the mount root is the process's own cgroup.
template <class Fn>
void walk_up(const Cgroup& cg, Fn&& fn) {
  std::string rel = cg.path;
  for (;;) {
    const std::string dir = cg.base + (rel == "/" ? "" : rel);
    if (exists(dir)) fn(dir);
    if (rel.empty() || rel == "/") break;
    const std::size_t slash = rel.find_last_of('/');
    rel = slash == 0 || slash == std::string::npos ? "/" : rel.substr(0, slash);
  }
}

// The tightest cgroup memory limit and the directory it comes from; bytes = -1 if none.
struct MemLimit {
  long long bytes = -1;
  std::string dir;
  bool v2 = false;
};
MemLimit cgroup_memory_limit() {
  MemLimit best;
  const Cgroup cg = find_cgroup("memory");
  if (!cg) return best;
  walk_up(cg, [&](const std::string& dir) {
    long long v = read_number(dir + (cg.v2 ? "/memory.max" : "/memory.limit_in_bytes"));
    if (!cg.v2 && v >= (1LL << 62)) v = -1;  // v1 reports "unlimited" as a huge page-rounded number
    if (v >= 0 && (best.bytes < 0 || v < best.bytes)) best = {v, dir, cg.v2};
  });
  return best;
}

// The cgroup CPU quota in whole CPUs (rounded up); 0 if unlimited or unknown.
int cgroup_cpu_quota() {
  const Cgroup cg = find_cgroup("cpu");
  if (!cg) return 0;
  int best = 0;
  walk_up(cg, [&](const std::string& dir) {
    long long quota = -1, period = -1;
    if (cg.v2) {
      const std::string s = read_line(dir + "/cpu.max");  // "<quota|max> <period>"
      const std::size_t sp = s.find(' ');
      if (sp != std::string::npos) quota = parse_number(s.substr(0, sp)), period = parse_number(s.substr(sp + 1));
    } else {
      quota = read_number(dir + "/cpu.cfs_quota_us");  // "-1" (unlimited) parses as -1
      period = read_number(dir + "/cpu.cfs_period_us");
    }
    if (quota > 0 && period > 0) {
      const int cpus = int(std::max(1LL, (quota + period - 1) / period));
      if (best == 0 || cpus < best) best = cpus;
    }
  });
  return best;
}

// The CPUs this process may run on (sched_getaffinity), growing the mask past 1024 CPUs if needed.
std::vector<int> affinity_cpus() {
  std::vector<int> cpus;
  for (int n = 1024; n <= (1 << 18) && cpus.empty(); n *= 2) {
    cpu_set_t* set = CPU_ALLOC(n);
    if (!set) break;
    const std::size_t size = CPU_ALLOC_SIZE(n);
    CPU_ZERO_S(size, set);
    const int rc = sched_getaffinity(0, size, set);
    const int err = errno;
    if (rc == 0)
      for (int c = 0; c < n; ++c)
        if (CPU_ISSET_S(c, size, set)) cpus.push_back(c);
    CPU_FREE(set);
    if (rc != 0 && err != EINVAL) break;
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
  // A CPU quota (docker --cpus, k8s limits) caps the threads worth running: spinning workers beyond it
  // only get throttled.
  if (const int quota = cgroup_cpu_quota(); quota > 0) t.logical_cpus = std::min(t.logical_cpus, quota);
  // Per CPU: its physical core (the SMT sibling list) and whether it is an efficiency core. Intel hybrid
  // parts list their E-cores in /sys/devices/cpu_atom/cpus; elsewhere a clearly lower speed figure (Arm
  // cpu_capacity, else the max frequency, < 80% of the fastest) marks one. Best effort: only the counts are
  // reported, and production code uses logical_cpus alone.
  const bool intel_hybrid = exists("/sys/devices/cpu_atom/cpus") && exists("/sys/devices/cpu_core/cpus");
  const std::set<int> atom = intel_hybrid ? parse_cpu_list(read_line("/sys/devices/cpu_atom/cpus")) : std::set<int>{};
  struct Cpu {
    long long speed;
    std::string core;
    bool atom;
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
    info.push_back({speed, core, atom.count(c) > 0});
    fastest = std::max(fastest, speed);
  }
  std::set<std::string> perf, eff;
  for (const Cpu& x : info) {
    const bool slow = intel_hybrid ? x.atom : fastest > 0 && x.speed >= 0 && double(x.speed) < 0.8 * double(fastest);
    (slow ? eff : perf).insert(x.core);
  }
  t.performance_cores = int(perf.size());
  t.efficiency_cores = int(eff.size());
  if (t.performance_cores == 0) t.performance_cores = std::max(1, int(info.size()) - t.efficiency_cores);
  // Keep performance + efficiency <= logical when a quota lowered logical_cpus.
  if (t.performance_cores + t.efficiency_cores > t.logical_cpus) {
    t.efficiency_cores = std::max(0, std::min(t.efficiency_cores, t.logical_cpus - 1));
    t.performance_cores = std::max(1, t.logical_cpus - t.efficiency_cores);
  }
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
  const MemLimit limit = cgroup_memory_limit();
  if (limit.bytes > 0 && (mem == 0 || std::uint64_t(limit.bytes) < mem)) mem = std::uint64_t(limit.bytes);
  return mem;
}

std::uint64_t available_memory_bytes() {
  bool known = false;
  std::uint64_t avail = 0;
  if (const long long kb = read_keyed("/proc/meminfo", "MemAvailable:"); kb >= 0) {
    avail = std::uint64_t(kb) * 1024;
    known = true;
  }
  // Inside a memory limit: the limit minus what that cgroup uses, not counting reclaimable page cache.
  const MemLimit limit = cgroup_memory_limit();
  if (limit.bytes > 0) {
    long long used = read_number(limit.dir + (limit.v2 ? "/memory.current" : "/memory.usage_in_bytes"));
    const long long cache = read_keyed(limit.dir + "/memory.stat", limit.v2 ? "inactive_file" : "total_inactive_file");
    if (used < 0) used = 0;
    if (cache > 0) used = std::max(0LL, used - cache);
    const std::uint64_t headroom = limit.bytes > used ? std::uint64_t(limit.bytes - used) : 0;
    avail = known ? std::min(avail, headroom) : headroom;
    known = true;
  }
  return known ? avail : physical_memory_bytes() / 2;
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
