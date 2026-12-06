// gs::api thread priorities (include/gpusolver/api/threads.hpp) over the platform layer's thread QoS
// (gpusolver/thread_pool.hpp, src/platform).
#include "gpusolver/api/threads.hpp"

#include "gpusolver/thread_pool.hpp"
#include "session/hu_backend.hpp"

namespace gs::api {

namespace {
// ThreadClass and gs::ThreadQos list the same classes in the same order.
static_assert(int(ThreadClass::kInteractive) == int(ThreadQos::kUserInteractive));
static_assert(int(ThreadClass::kUserInitiated) == int(ThreadQos::kUserInitiated));
static_assert(int(ThreadClass::kDefault) == int(ThreadQos::kDefault));
static_assert(int(ThreadClass::kUtility) == int(ThreadQos::kUtility));
static_assert(int(ThreadClass::kBackground) == int(ThreadQos::kBackground));

// Scheduling tier: a lower tier is scheduled below a higher one.
int tier(ThreadClass c) {
#if defined(__APPLE__)
  return -int(c);  // QoS order
#elif defined(__linux__)
  return c == ThreadClass::kUtility || c == ThreadClass::kBackground ? 0 : 1;  // SCHED_BATCH < SCHED_OTHER
#else
  (void)c;
  return 0;  // not implemented (Windows: multiplatform.md P5)
#endif
}
}  // namespace

std::string thread_class_name(ThreadClass c) noexcept {
  switch (c) {
    case ThreadClass::kInteractive:
      return "user-interactive";
    case ThreadClass::kUserInitiated:
      return "user-initiated";
    case ThreadClass::kDefault:
      return "default";
    case ThreadClass::kUtility:
      return "utility";
    case ThreadClass::kBackground:
      return "background";
  }
  return "?";
}

ThreadClass solver_thread_class(Performance perf) noexcept {
  return ThreadClass(int(session::HuBackend::qos_for(perf)));
}

bool set_current_thread_class(ThreadClass c) noexcept {
  try {
#if defined(__APPLE__) || defined(__linux__)
    return set_current_thread_qos(ThreadQos(int(c)));
#else
    (void)c;
    return false;
#endif
  } catch (...) {
    return false;
  }
}

bool current_thread_class(ThreadClass& out) noexcept {
  try {
#if defined(__APPLE__) || defined(__linux__)
    const auto q = current_thread_qos();
    if (!q) return false;
    out = ThreadClass(int(*q));
    return true;
#else
    (void)out;
    return false;
#endif
  } catch (...) {
    return false;
  }
}

bool schedules_below(ThreadClass lower, ThreadClass higher) noexcept { return tier(lower) < tier(higher); }

}  // namespace gs::api
