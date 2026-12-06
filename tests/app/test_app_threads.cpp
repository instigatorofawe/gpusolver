// G-QoS (gui.md §3.6, R3.1): the solver's class per profile, the platform ordering, and the app's threads
// (the QueryWorker and the save / open helpers) at the query class.
#include <atomic>

#include "app/job_model.hpp"
#include "app/query_worker.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/threads.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_threads_classes) {
  CHECK(api::solver_thread_class(api::Performance::kMax) == api::ThreadClass::kInteractive);
  CHECK(api::solver_thread_class(api::Performance::kBalanced) == api::ThreadClass::kUserInitiated);
  CHECK(api::solver_thread_class(api::Performance::kBackground) == api::ThreadClass::kUtility);
  CHECK(api::thread_class_name(api::ThreadClass::kUserInitiated) == "user-initiated");
  CHECK(!api::schedules_below(api::ThreadClass::kInteractive, api::ThreadClass::kInteractive));
  CHECK(!api::schedules_below(api::ThreadClass::kInteractive, api::ThreadClass::kUtility));
#if defined(__APPLE__) || defined(__linux__)  // Linux: nice values in the class order (thread_pool.hpp)
  CHECK(api::schedules_below(api::ThreadClass::kUserInitiated, api::kUiThreadClass));
  CHECK(api::schedules_below(api::ThreadClass::kDefault, api::kQueryThreadClass));
  CHECK(api::schedules_below(api::ThreadClass::kUtility, api::kUiThreadClass));
  CHECK(api::schedules_below(api::solver_thread_class(api::Performance::kBalanced), api::kUiThreadClass));
#endif
  // Background is below the UI everywhere the platform layer exists.
#if defined(__APPLE__) || defined(__linux__)
  CHECK(api::schedules_below(api::solver_thread_class(api::Performance::kBackground), api::kUiThreadClass));
#endif
}

TEST(app_threads_query_worker_class) {
#if defined(__APPLE__) || defined(__linux__)
  QueryWorker w;
  std::atomic<int> got{-1};
  w.submit([&] {
    api::ThreadClass c{};
    got = api::current_thread_class(c) ? int(c) : -2;
  });
  CHECK(test::wait_until(10, [&] { return got.load() != -1; }));
  CHECK_EQ(got.load(), int(api::kQueryThreadClass));
#endif
}

TEST(app_threads_job_model_profile) {
  JobModel m("hu_postflop_stub");
  CHECK(m.performance() == api::Performance::kBalanced);
  CHECK(m.solver_thread_class() == api::ThreadClass::kUserInitiated);
  m.set_performance(api::Performance::kBackground, 0);
  CHECK(m.solver_thread_class() == api::ThreadClass::kUtility);
#if defined(__APPLE__) || defined(__linux__)
  CHECK(m.solver_below_ui());
#endif
}
