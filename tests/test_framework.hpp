// Minimal self-registering test harness (no external dependencies).
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); CHECK_NEAR(a, b, tol); }
// Run all tests: ./gpusolver_tests        Filter by substring: ./gpusolver_tests showdown
#pragma once

#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace gs::test {

struct Case {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<Case>& registry() {
  static std::vector<Case> cases;
  return cases;
}

inline int& failures() {
  static int n = 0;
  return n;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

// Multiplier for the time windows of timing-sensitive tests: slow machines (CI VMs) set
// GPUSOLVER_TEST_TIME_SCALE (e.g. 4) so a window still spans enough solver batches. Default 1.
inline double time_scale() {
  static const double s = [] {
    const char* e = std::getenv("GPUSOLVER_TEST_TIME_SCALE");
    const double v = e ? std::atof(e) : 1.0;
    return v >= 1.0 ? v : 1.0;
  }();
  return s;
}

inline void report(const char* file, int line, const std::string& msg) {
  ++failures();
  std::cerr << "  FAILED " << file << ":" << line << ": " << msg << "\n";
}

}  // namespace gs::test

#define GS_CAT_(a, b) a##b
#define GS_CAT(a, b) GS_CAT_(a, b)

#define TEST(name)                                                                 \
  static void GS_CAT(gs_test_fn_, name)();                                         \
  static ::gs::test::Registrar GS_CAT(gs_test_reg_, name)(#name, GS_CAT(gs_test_fn_, name)); \
  static void GS_CAT(gs_test_fn_, name)()

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) ::gs::test::report(__FILE__, __LINE__, "CHECK(" #cond ")"); \
  } while (0)

#define CHECK_EQ(a, b)                                                                     \
  do {                                                                                     \
    const auto& gs_a_ = (a);                                                               \
    const auto& gs_b_ = (b);                                                               \
    if (!(gs_a_ == gs_b_))                                                                 \
      ::gs::test::report(__FILE__, __LINE__,                                               \
                         "CHECK_EQ(" #a ", " #b "): " + std::to_string(gs_a_) + " vs " +  \
                             std::to_string(gs_b_));                                       \
  } while (0)

#define CHECK_NEAR(a, b, tol)                                                              \
  do {                                                                                     \
    const double gs_a_ = (a), gs_b_ = (b);                                                 \
    if (!(std::fabs(gs_a_ - gs_b_) <= (tol)))                                              \
      ::gs::test::report(__FILE__, __LINE__,                                               \
                         "CHECK_NEAR(" #a ", " #b "): " + std::to_string(gs_a_) + " vs " + \
                             std::to_string(gs_b_));                                       \
  } while (0)
