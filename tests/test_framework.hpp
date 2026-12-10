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

template <class A, class B>
void check_eq(const A& a, const B& b, const char* file, int line, const char* expr_a, const char* expr_b) {
  if (!(a == b))
    report(file, line,
           std::string("CHECK_EQ(") + expr_a + ", " + expr_b + "): " + std::to_string(a) + " vs " + std::to_string(b));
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

// Both operands go to check_eq as arguments of one call, so temporaries in them live until the comparison and
// the report are done. (Binding them to `const auto&` locals did not: in CHECK_EQ(make().member(), x) the
// temporary died at the end of the declaration and the comparison read a dead object; docs/design/health1.md.)
// As function arguments, `a` and `b` are evaluated in an unspecified order: operands must not depend on each
// other's side effects.
#define CHECK_EQ(a, b) ::gs::test::check_eq((a), (b), __FILE__, __LINE__, #a, #b)

#define CHECK_NEAR(a, b, tol)                                                              \
  do {                                                                                     \
    const double gs_a_ = (a), gs_b_ = (b);                                                 \
    if (!(std::fabs(gs_a_ - gs_b_) <= (tol)))                                              \
      ::gs::test::report(__FILE__, __LINE__,                                               \
                         "CHECK_NEAR(" #a ", " #b "): " + std::to_string(gs_a_) + " vs " + \
                             std::to_string(gs_b_));                                       \
  } while (0)
